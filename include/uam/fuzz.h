/*
 * uam/fuzz.h - A persistent-mode fuzz harness on top of snapshots and coverage.
 *
 * Lifecycle:
 *   1. Boot until the first arrival at the begin pc. The coverage counted so far is
 *      the INIT map.
 *   2. Take a snapshot there.
 *   3. For every input: restore the snapshot, clear the map and the coverage
 *      predecessor, deliver the input through the selected route, run until the
 *      iteration ends, a crash check fires or the per-iteration budget runs out, and
 *      classify the outcome. A crash never ends the campaign: the next input starts
 *      from the snapshot again, since nothing outside the machine died.
 *
 * Iteration boundaries come in two modes: *paired* (begin pcs and end pcs) and
 * *begin-only* (an iteration ends when a begin pc is reached again). Both are PC
 * hooks. A coverage site at a boundary pc is counted by its hook, before the map is
 * published: the begin's hit belongs to the map it closes (INIT, or the previous
 * iteration in begin-only mode), an end's to the iteration it ends, and an
 * iteration's first count is the site after the begin, with an empty history. Crash
 * checks: crash pcs (an RTOS's fatal-error or exception handler), the exception observer
 * filtered by exception class, interrupts from chosen lines (a watchdog's warning
 * interrupt), a reset during an iteration, a STOP guard touched (uam/guard.h), and the
 * run's stop reasons (fault loop, internal error; deadlock and livelock are hangs;
 * the instruction budget is a timeout).
 *
 * The same input after the same snapshot gives the same map and the same result, on
 * the interpreter and on the JIT. Nothing here knows any fuzzer's formats: frontends
 * (a replay tool, a network protocol) sit behind uam_fuzz_frontend.
 *
 * While it exists the harness adds an exception observer and, with crash interrupt lines,
 * an interrupt observer to the machine, beside any the board or other tools have (they
 * keep being called; a stop from any of them stops the run), and removes only its own on
 * destroy. It adds a reset hook of its own in the same way, places a coverage instrument
 * ("fuzz-cov", coverage.h) and owns the coverage map.
 *
 * Dependencies: machine.h, coverage.h, guard.h, mmio_rule.h (the input stream type), uninit.h.
 */
#ifndef UAM_FUZZ_H
#define UAM_FUZZ_H

#include <stdio.h>

#include "uam/coverage.h"
#include "uam/mmio_rule.h"
#include "uam/guard.h"
#include "uam/input.h"
#include "uam/machine.h"
#include "uam/snapshot.h"
#include "uam/uninit.h"

typedef enum uam_fuzz_verdict {
    UAM_FUZZ_OK,            /* the iteration ended normally */
    UAM_FUZZ_CRASH_FAULT,   /* detail: pc of the faulting instruction */
    UAM_FUZZ_CRASH_ORACLE,  /* detail: the crash pc reached (0 for a reset, the status
                             * for a non-zero halt, the matching lines for a crashing
                             * interrupt) */
    UAM_FUZZ_HANG,          /* detail: the uam_stop_reason (deadlock, livelock) */
    UAM_FUZZ_TIMEOUT,       /* detail: 0 */
    UAM_FUZZ_REJECTED,      /* the route could not deliver the input (it returned
                             * UAM_ERR_REJECTED): nothing ran. detail: 0 */
    UAM_FUZZ_CRASH_GUARD,   /* a STOP guard (guard.h: a route's redzone, a --guard) was
                             * hit: detail: pc of the instruction that touched it */
    UAM_FUZZ_CRASH_PEER,    /* a world of several machines: another machine than the one
                             * under test stopped first (a fault, a non-zero status, a stop
                             * of its own): detail: UAM_FUZZ_PEER_DETAIL (the result's
                             * peer_* fields say the same) */
} uam_fuzz_verdict;

/* A peer's verdict's detail: the machine's index in its world plus one in the top byte, the
 * reason it stopped (uam_stop_reason) in the next, and below them its stop status for a
 * request or halt, else the pc of the hart that stopped it, or of its first where no one
 * hart did (48 bits). */
#define UAM_FUZZ_PEER_DETAIL(index, reason, low)                                          \
    ((uint64_t)((index) + 1u) << 56 | (uint64_t)((reason) & 0xFFu) << 48                  \
     | ((uint64_t)(low) & UINT64_C(0xFFFFFFFFFFFF)))

const char *uam_fuzz_verdict_str(uam_fuzz_verdict v);

/* Exception classes that count as a crash (uam_fuzz_config.crash_exc). */
enum uam_fuzz_exc_class {
    UAM_FUZZ_EXC_FETCH  = 1u << 0,  /* instruction fetch bus fault */
    UAM_FUZZ_EXC_LOAD   = 1u << 1,  /* load bus fault */
    UAM_FUZZ_EXC_STORE  = 1u << 2,  /* store / atomic bus fault */
    UAM_FUZZ_EXC_ALIGN  = 1u << 3,  /* misaligned access */
    UAM_FUZZ_EXC_XLATE  = 1u << 4,  /* translation fault (TLB miss, protection): firmware
                                     * with a TLB takes these routinely */
    UAM_FUZZ_EXC_TRAP   = 1u << 5,  /* TRAP EXCEPTION: illegal instruction, but also
                                     * system calls and breakpoints, per ISA */
    UAM_FUZZ_EXC_SYSREG = 1u << 6,  /* a rejected system register access or helper */
};
#define UAM_FUZZ_EXC_DEFAULT (UAM_FUZZ_EXC_FETCH | UAM_FUZZ_EXC_LOAD | UAM_FUZZ_EXC_STORE \
                              | UAM_FUZZ_EXC_ALIGN)
#define UAM_FUZZ_EXC_ALL     0x7Fu

/* "fetch,load,trap", "all", "none", "default". false on an unknown name. */
bool uam_fuzz_parse_exc_classes(const char *s, unsigned *out);

typedef struct uam_fuzz_config {
    uint64_t        begin_pc;      /* where an iteration begins (the snapshot is taken there) */
    const uint64_t *more_begin_pcs; /* other begins, each like begin_pc (copied): the snapshot
                                    * is taken at whichever begin the boot reaches first, and
                                    * during an iteration any begin ends it (begin-only) or
                                    * opens a nested level (paired + nested) */
    size_t          n_more_begin_pcs;
    const uint64_t *end_pcs;       /* paired mode: reaching any of these ends an iteration
                                    * (copied; none: begin-only mode) */
    size_t          n_end_pcs;
    bool            nested;        /* paired: a begin during an iteration opens a nested
                                    * level and every end closes one; only the end that
                                    * closes the outermost level ends the iteration
                                    * (recursion stays in one input) */
    uint64_t        iter_insns;    /* per-iteration budget (0: UAM_FUZZ_DEFAULT_ITER_INSNS) */
    uint64_t        boot_insns;    /* budget to reach the first begin (0: unlimited) */
    uint32_t        begin_skip;    /* boot passes the begin pc this many times and takes the
                                    * snapshot at the next arrival: firmware that runs its
                                    * handler during start-up; all of it is INIT */
    unsigned        crash_exc;     /* enum uam_fuzz_exc_class */
    const uint64_t *crash_pcs;     /* copied */
    size_t          n_crash_pcs;
    uint64_t        crash_irq_lines; /* an interrupt from any of these lines (bit i =
                                    * line i, as wired to the ISA) is a crash */
    uint32_t        map_size;      /* coverage map bytes, a power of two (0: 64 KiB) */
    uam_cov_history history;       /* COV history shape (zero: classic one-predecessor
                                    * edges; uam_fuzz_set_block_coverage always is) */
    bool            skip_repeats;  /* a site counts only when another site counted since
                                    * its last count (uam_cov_state.skip_repeat) */
    const char     *save_snapshot; /* if set: the begin snapshot is also saved to this file
                                    * (uam_snapshot_save; a world of several machines:
                                    * uam_world_snapshot_save) once the boot reached it, so
                                    * that other processes can start from it (--fuzz-snapshot) */
    uint64_t        iter_time;     /* a world of several machines: an iteration's bound in
                                    * world time, from the begin snapshot's (0: the world time
                                    * iter_insns ticks of the machine under test's clock
                                    * take, uam_machine_world_span) */
    /* Harts (of m; NULL: as on a machine of one hart). */
    uam_hart       *hart;          /* the fuzz target: the begin and end pcs are its alone
                                    * (NULL: any hart's arrival counts); and its ISA, pc and
                                    * view stand for the harness wherever one hart's are
                                    * taken (uam_fuzz_hart) */
    uam_hart       *crash_pc_hart; /* the crash pcs are this hart's alone (NULL: any hart's) */
    uam_hart       *cov_hart;      /* coverage (sites or blocks) counts on this hart alone
                                    * (NULL: on every hart), and by its plain pcs, whatever
                                    * its group */
    uam_group_by    group_by;      /* what is a group (uam_fuzz_group): zero, by ISA */
} uam_fuzz_config;

#define UAM_FUZZ_GROUPS_MAX 256u   /* more groups than a fuzz peer can be told: refused */

#define UAM_FUZZ_DEFAULT_ITER_INSNS UINT64_C(10000000)

/*
 * Reads of memory nothing wrote (uam/uninit.h). When the machine has the check
 * (uam_uninit_create; the harness finds it by its type, "uninit"), an iteration that
 * ended normally and ran code the harness had not seen before (or every one,
 * uam_fuzz_set_uninit_policy) is run a second time from
 * the same snapshot with the pages nothing wrote filled with the pattern, and the two
 * runs are compared: the verdict, the instruction count, the path through the coverage
 * map and everything the devices were sent. A difference means the input made the
 * firmware depend on a byte it never wrote. The result is in uam_fuzz_result.uninit; the
 * harness's own state (the map, the hit lists, the last result, the statistics) is as
 * the first run left it.
 */
#define UAM_FUZZ_UNINIT_VERDICT (1u << 0)   /* the filled run ended another way */
#define UAM_FUZZ_UNINIT_DETAIL  (1u << 1)   /* ... or at another pc, status or line */
#define UAM_FUZZ_UNINIT_INSNS   (1u << 2)   /* it ran a different number of instructions */
#define UAM_FUZZ_UNINIT_PATH    (1u << 3)   /* it took another path through the coverage map */
#define UAM_FUZZ_UNINIT_OUTPUT  (1u << 4)   /* the devices were sent something else */

typedef struct uam_fuzz_uninit_result {
    bool     checked;     /* the iteration was run again with memory filled */
    bool     diverged;    /* ... and ended differently (kinds says how) */
    bool     novel;       /* diverged, and no earlier one had this detail */
    unsigned kinds;       /* UAM_FUZZ_UNINIT_*: what differed */
    uint64_t detail;      /* names the finding: the pc of the first read of a page nothing
                           * had written when there was one, else the kinds above in the top
                           * byte and the pc the filled run ended at below */
    uam_fuzz_verdict verdict;   /* how the filled run ended */
    uint64_t insns;             /* ... and how long it ran */
    const uam_uninit_touch *touch;   /* its reads of pages nothing had written, first ones */
    size_t   n_touch;
    uint64_t touch_total;
} uam_fuzz_uninit_result;

/* Everything known about the last iteration (or the boot). */
typedef struct uam_fuzz_result {
    uam_fuzz_verdict verdict;
    uint64_t         detail;
    uam_stop_reason  stop;        /* how uam_machine_run returned */
    uint64_t         pc;          /* pc of the processor that ended it (uam_machine_ended_by);
                                   * no one hart did (a timeout, a hang): the harness's
                                   * hart's (uam_fuzz_hart) */
    uam_hart        *hart;        /* the hart that ended it (uam_machine_ended_by); NULL: no one
                                   * hart of the machine under test did (a timeout, a hang,
                                   * a refused input, another machine's stop) */
    unsigned         group;       /* that hart's group (uam_fuzz_group; hart NULL: 0). A crash's
                                   * identity is (verdict, detail, group) */
    uint64_t         insns;       /* instructions the iteration retired (all processors) */
    bool             exc_valid;   /* a crashing exception: */
    uam_exception    exc;
    bool             reset;       /* the machine was reset during the iteration */
    bool             irq_valid;   /* a crashing interrupt (crash_irq_lines): */
    uam_interrupt    irq;
    bool             guard_valid; /* CRASH_GUARD, or a CRASH_FAULT a FAULT guard raised: */
    uam_guard_hit    guard;       /* the hit (its name is valid while the guard exists) */
    uam_fuzz_uninit_result uninit;   /* with an uninit check: see above; the touch
                                   * list is valid until the next iteration */
    /* UAM_FUZZ_CRASH_PEER: the machine that stopped (its index in the world, its name, valid
     * while the world is), why, its stop status, and the pc of the hart that stopped it (no
     * one hart did: of its first) */
    unsigned         peer;
    const char      *peer_name;
    uam_stop_reason  peer_stop;
    int64_t          peer_status;
    uint64_t         peer_pc;
} uam_fuzz_result;

/* uam_fuzz_frontend.report kind */
enum { UAM_FUZZ_KIND_INIT = 1, UAM_FUZZ_KIND_ITER = 2 };

typedef struct uam_fuzz_info {
    uint32_t    map_size;
    const char *scheme;     /* coverage scheme ("none", "blocks", or what set_sites named) */
    const char *arch;       /* e.g. "rv32imac", "mips32" (the ISA's name; a fuzz peer hears the
                             * byte order apart, uam_hart_big_endian) */
    const char *isa;
} uam_fuzz_info;

/*
 * A source of inputs and a sink of results. next_input returns > 0 with an input
 * (valid until the next call), 0 when there are no more, < 0 on error. report is
 * called once with kind INIT (id 0, the boot map) and then once per input.
 */
typedef struct uam_fuzz_frontend {
    uam_status (*hello)(void *ctx, const uam_fuzz_info *info);
    int        (*next_input)(void *ctx, uint8_t **data, size_t *len, uint64_t *id);
    uam_status (*report)(void *ctx, uint64_t id, uam_fuzz_verdict v, uint64_t detail,
                         const uint8_t *map, size_t map_size, int kind);
    void       (*bye)(void *ctx);
} uam_fuzz_frontend;

typedef struct uam_fuzz uam_fuzz;

/* A fix-up for mutated inputs (uam_input_fixup_fn, machine.h). Selecting a machine input
 * as the route takes that input's fix-up; this sets or clears it directly (after
 * uam_fuzz_select_route). uam_fuzz_fixup applies it: the new length, or len with none. */
void       uam_fuzz_set_fixup(uam_fuzz *f, uam_input_fixup_fn fn, void *ctx);
size_t     uam_fuzz_fixup(uam_fuzz *f, uint8_t *data, size_t len, size_t cap);

/* Delivers an input to the guest; the same type as a machine input (machine.h).
 * UAM_ERR_REJECTED: this input cannot be delivered (too long for the buffer, not in the
 * shape the route needs): the iteration's verdict is UAM_FUZZ_REJECTED and the campaign
 * goes on. Any other error is the harness's and stops it. */
typedef uam_input_fn uam_fuzz_deliver_fn;

/*
 * NULL on a bad configuration (err says why). m is the machine under test. In a world of
 * several machines (world.h; REDESIGN 21.8) the others run beside it in exact time: the
 * snapshot at the begin pc is the world's (uam_world_snapshot_take), every input starts from
 * it (uam_world_snapshot_restore_changed: a machine nothing reached since is left as it
 * stands), and an iteration runs the world (uam_world_step_until, UAM_WORLD_END_FIRST, which
 * the harness sets) until m reaches an end pc, stops, retires its instruction budget, or the
 * world reaches the iteration's time bound (cfg.iter_time): a timeout where m is running, a
 * hang where it waits. Its boundaries, oracles, guards, routes, coverage and compare logging
 * are m's alone; the others pay no instrumentation. Another machine that stops first ends the
 * iteration with UAM_FUZZ_CRASH_PEER, unless it stopped by request or halt with status 0 (it
 * finished: the iteration goes on without it). Every machine must save and restore
 * (UAM_NEED_SNAPSHOT, UAM_NEED_RESTORABLE over the world).
 */
uam_fuzz  *uam_fuzz_create(uam_machine *m, const uam_fuzz_config *cfg, char *err, size_t errlen);
/* The machine under test. */
uam_machine *uam_fuzz_machine(const uam_fuzz *f);
/* A world of several machines: the world's snapshot every input starts from, after
 * uam_fuzz_boot (NULL before, and for a machine alone). The harness's; a caller that
 * restores another snapshot into the world, or changes a machine from outside a run, must
 * restore this one whole (uam_world_snapshot_restore) before the next input. */
const uam_world_snapshot *uam_fuzz_world_snapshot(const uam_fuzz *f);
void       uam_fuzz_destroy(uam_fuzz *f);

/* Coverage source, before uam_fuzz_boot. Without one the map stays zero. `scheme`
 * names it for frontends (uam_fuzz_info.scheme). */
uam_status uam_fuzz_set_sites(uam_fuzz *f, const uam_cov_site *sites, size_t n,
                              const char *scheme, char *err, size_t errlen);
uam_status uam_fuzz_set_block_coverage(uam_fuzz *f);
/* Block coverage with options (cov.h; o->mask 0: the map's), named `scheme` for
 * frontends ("blocks" if NULL). The history shape is uam_fuzz_config.history. */
uam_status uam_fuzz_set_block_coverage_ex(uam_fuzz *f, const uam_cov_block_opts *o,
                                          const char *scheme);

/*
 * Input routes. Built in, by spec string:
 *   "mem:ADDR[,len=ADDR][,max=N][,reject][,before=N[:DIR]][,after[=N][:DIR]]
 *        [,extent=@OFF:SZ[:le|:be][+D|-D]][,hart=NAME][,space=NAME]"
 *                                  write the input to guest memory at virtual ADDR as the
 *                                  hart sees it (hart=, else uam_fuzz_hart; the space it
 *                                  executes in), or in space= (a virtual address translated
 *                                  through hart=, else the space's first hart; a space no
 *                                  hart executes in takes physical addresses, words in
 *                                  the fuzz target's byte order), optionally its length as
 *                                  a 32-bit word in that hart's byte order, truncated to N bytes (default 4096), or with
 *                                  "reject" refused when longer (verdict REJECTED).
 *                                  Redzones around the buffer [ADDR, ADDR + max) are STOP
 *                                  guards (guard.h), so touching one is CRASH_GUARD; DIR is
 *                                  r, w or rw (the default); they are in the route's space:
 *                                    before=N   [ADDR - N, ADDR): an under-read/-write
 *                                    after[=N]  [ADDR + L, ADDR + max + N): past the input's
 *                                               legitimate extent L - the unused rest of
 *                                               the buffer and N bytes beyond it (default 0)
 *                                  L is the delivered byte count, or with "extent" the
 *                                  SZ-byte (1, 2, 4, 8) length field at input offset OFF, in
 *                                  the given byte order (default the hart's), plus D; never
 *                                  less than the end of the field itself. An input too short
 *                                  to hold the field gets no after zone.
 *                                  Older forms: "guard" = after:r; "guard=@OFF:SZ[+-D]" =
 *                                  after:r,extent=@OFF:SZ[+-D]; "guardabs=ADDR:N" a fixed
 *                                  read zone [ADDR, ADDR+N).
 *   "events:/STREAM[,every=TICKS]" the input as events (uam_fuzz_events, below) entering the
 *                                  world's input stream /STREAM (input.h), which a device of
 *                                  the machine under test takes and nothing but a tool feeds
 *                                  (uam_input_tool_open; uam-run --input tool). Without
 *                                  every= all enter at the begin, before the guest goes on:
 *                                  more than the stream then has room for (the frontend's
 *                                  and UAM_INPUT_QUEUE) is verdict REJECTED. With it record k
 *                                  enters k * TICKS (at least 1, of the machine's root clock)
 *                                  after the begin, in an ordinary timer; one that finds the
 *                                  queue full is lost and the others keep their ticks. What
 *                                  is left when the iteration ends never enters. The timers
 *                                  are rounds uam_machine_set_max_stall counts, as a script's
 *                                  are: a guest that sleeps through that many events is a
 *                                  hang (livelock). Refused by name: a stream that is not
 *                                  there, a script's or another source's, one no device of
 *                                  the machine under test takes, one held or under a recorder.
 * Registered: uam_fuzz_add_route, then the machine's inputs (uam_machine_add_input,
 * e.g. a board's "uart0"). uam_fuzz_mmio_deliver feeds a uam_mmio_input (ctx) for
 * --mmio-rule input registers; the runner registers it as "mmio".
 */
uam_status uam_fuzz_add_route(uam_fuzz *f, const char *name, uam_fuzz_deliver_fn fn, void *ctx);
uam_status uam_fuzz_select_route(uam_fuzz *f, const char *spec, char *err, size_t errlen);
uam_status uam_fuzz_mmio_deliver(void *ctx, uam_machine *m, const uint8_t *data, size_t len);

/* The events of an input of the events: route: how many (a record every 8 bytes, and one for
 * what is left over), the first max of them in ev. Any bytes are events. A record is laid out
 * as the stream's encoding (UAM_INPUT_EVENT_SIZE: device, kind, code, value, little-endian), and
 * read so that each is of a kind: the kind is 1 + ((byte 1 - 1) mod 4), so the encoding's own
 * (uam_input_kind: 1 a key, 2 a button, 3 a motion, 4 an axis) is read as itself and 0 as 4,
 * and a key's or a button's value is the lowest bit of value (1 pressed, 0 released). So the
 * bytes a stream recorded are an input that enters the same events, its presses being 0 or 1.
 * The bytes a last record lacks read as 0. Codes and devices are taken as they are: a frontend passes over what it does not
 * know. (docs/fuzz-formats.md) */
size_t     uam_fuzz_events(const uint8_t *data, size_t len, uam_input_event *ev, size_t max);

/* Called by uam_fuzz_boot at the first begin, before the snapshot (e.g. to check that
 * the code there is what a site list expects). Non-OK fails the boot. */
typedef uam_status (*uam_fuzz_boot_fn)(void *ctx, uam_fuzz *f, uam_machine *m);
void       uam_fuzz_set_boot_hook(uam_fuzz *f, uam_fuzz_boot_fn fn, void *ctx);

/* Sees every map uam_fuzz_run publishes (the INIT map, then one per input), whatever
 * the frontend: a side channel such as a shared-memory exporter. */
typedef void (*uam_fuzz_observer_fn)(void *ctx, uint64_t id, int kind, uam_fuzz_verdict v,
                                     uint64_t detail, const uint8_t *map, size_t map_size);
void       uam_fuzz_set_observer(uam_fuzz *f, uam_fuzz_observer_fn fn, void *ctx);

/* Boot to the first begin and take the snapshot. Fails (with r filled in) if the run
 * stops anywhere else (cfg.boot_insns bounds it). */
uam_status uam_fuzz_boot(uam_fuzz *f, uam_fuzz_result *r);
/* One iteration (after uam_fuzz_boot). The machine is left where the iteration
 * stopped, for inspection. Non-OK only for harness errors (route, snapshot, or an
 * internal error of the core, UAM_STOP_ERROR, which is never the input's fault). */
uam_status uam_fuzz_run_one(uam_fuzz *f, const uint8_t *data, size_t len, uam_fuzz_result *r);
/* The whole loop with a frontend: boot, hello (after the boot, whether or not it
 * succeeded), INIT report, one report per input, bye. */
uam_status uam_fuzz_run(uam_fuzz *f, const uam_fuzz_frontend *fe, void *ctx);

const uint8_t         *uam_fuzz_map(const uam_fuzz *f, size_t *size);
/* The buckets the map just published set (non-zero), as ascending indices; NULL when more
 * than max are set (send the whole map then) or on an allocation failure. The list is the
 * harness's, valid until the next iteration starts. The coverage op records each bucket
 * it sets first (uam_cov_touched, cpu.h), so the list costs O(buckets set), not O(map
 * size), unless an iteration sets more than the record holds (65536); then the map is
 * read. Asking for it also lets that iteration clear only those buckets. */
const uint32_t        *uam_fuzz_map_hits(uam_fuzz *f, size_t max, size_t *n);
/* The same buckets in the order first set, without the sort: what a campaign folds after
 * every run. NULL when the record overflowed (use uam_fuzz_map_hits). Valid until the next
 * iteration starts. */
const uint32_t        *uam_fuzz_map_touched(const uam_fuzz *f, size_t *n);
/* The per-iteration instruction budget, from now on (0: the default). */
void                   uam_fuzz_set_iter_insns(uam_fuzz *f, uint64_t insns);
/* Which iterations the uninitialised-read check re-runs (the machine must have an uninit
 * check, uam_uninit_create): UAM_FUZZ_UNINIT_NEW, the default, those that ended normally and hit a
 * bucket no earlier one hit (what a campaign keeps; a second run costs as much as the
 * first); UAM_FUZZ_UNINIT_ALL, every one that ended normally (replay). */
enum { UAM_FUZZ_UNINIT_NEW, UAM_FUZZ_UNINIT_ALL };
void                   uam_fuzz_set_uninit_policy(uam_fuzz *f, unsigned policy);
const uam_fuzz_result *uam_fuzz_last_result(const uam_fuzz *f);

/*
 * Compare logging (uam/cmp.h), off by default. With UAM_FUZZ_CMP_LOG the target's
 * compares are instrumented: an iteration armed with uam_fuzz_cmp_arm logs the values
 * they saw; the others pay a load and an untaken branch per compare. Setting other modes
 * discards translated code. uam_fuzz_cmp_arm (false without UAM_FUZZ_CMP_LOG) arms the
 * next iteration only; uam_fuzz_cmp_log is that iteration's log (NULL, n = 0, unless the
 * last iteration was armed), valid until the next one starts.
 */
#define UAM_FUZZ_CMP_LOG   (1u << 0)
uam_status             uam_fuzz_set_cmp(uam_fuzz *f, unsigned modes);
unsigned               uam_fuzz_cmp_modes(const uam_fuzz *f);
bool                   uam_fuzz_cmp_arm(uam_fuzz *f);
const uam_cmp_entry   *uam_fuzz_cmp_log(const uam_fuzz *f, size_t *n, uint64_t *dropped);
void                   uam_fuzz_get_info(const uam_fuzz *f, uam_fuzz_info *info);
/* The hart that stands for the harness: uam_fuzz_config.hart, else the machine's first.
 * info.arch and info.isa are its ISA's; a mem: route writes through it by default and a
 * fuzz peer hears its byte order. */
uam_hart              *uam_fuzz_hart(const uam_fuzz *f);
/* Groups: the harts whose pcs mean the same thing, as uam_fuzz_config.group_by says (uam_cov_groups,
 * coverage.h): by ISA the harts of one ISA, by hart each hart, shared all of them. They are
 * numbered from 0 in the order the harts were placed, uam_fuzz_hart's group first; a machine of
 * one ISA has, by ISA, the one group 0. Two harts of a group crashing at one pc are one crash,
 * harts of two groups two; and what a pc counts in the map (blocks, sites, boundary sites) and
 * the site its compares are logged under are the group's own (cov.h), group 0's those of a
 * machine of one group. h is of the machine under test (else 0). */
unsigned               uam_fuzz_group(const uam_fuzz *f, const uam_hart *h);
unsigned               uam_fuzz_ngroups(const uam_fuzz *f);
uam_group_by           uam_fuzz_grouping(const uam_fuzz *f);

/* Stop at the next instruction boundary and end uam_fuzz_run. Signal-safe. */
void       uam_fuzz_abort(uam_fuzz *f);
bool       uam_fuzz_aborted(const uam_fuzz *f);

/* Counts per verdict over the harness's life. */
typedef struct uam_fuzz_stats {
    uint64_t iterations;
    uint64_t by_verdict[UAM_FUZZ_CRASH_PEER + 1];
    uint64_t uninit_checked;     /* iterations run again with memory filled */
    uint64_t uninit_diverged;    /* ... and found to differ */
    /* a world of several machines: machines restored before an input, and machines left as
     * they stood (nothing reached them since the snapshot) */
    uint64_t machines_restored, machines_kept;
} uam_fuzz_stats;
const uam_fuzz_stats *uam_fuzz_get_stats(const uam_fuzz *f);

/* ---- replay frontend (fuzz/frontend_replay.c) --------------------------- */

/*
 * Runs each input file once - FILE, or every regular file in DIR in name order - and
 * prints one line per input to `out`. Its exit status is the most severe verdict of
 * any input: a crash (the kind of the first one), else a hang, else a timeout, else an
 * input whose run depended on memory nothing wrote (UAM_FUZZ_EXIT_UNINIT, only with that
 * check on), else a rejected input, else ok.
 */
#define UAM_FUZZ_EXIT_OK           0
#define UAM_FUZZ_EXIT_CRASH_FAULT  20
#define UAM_FUZZ_EXIT_CRASH_ORACLE 21
#define UAM_FUZZ_EXIT_HANG         22
#define UAM_FUZZ_EXIT_TIMEOUT      23
#define UAM_FUZZ_EXIT_REJECTED     24
#define UAM_FUZZ_EXIT_CRASH_GUARD  25
#define UAM_FUZZ_EXIT_UNINIT       26   /* an input's run depended on memory nothing wrote */
#define UAM_FUZZ_EXIT_CRASH_PEER   27   /* another machine of the world stopped first */
int uam_fuzz_exit_status(uam_fuzz_verdict v);

typedef struct uam_fuzz_replay uam_fuzz_replay;
extern const uam_fuzz_frontend uam_fuzz_replay_frontend;
/* NULL if path cannot be read (logged). `f` gives the result details printed. */
uam_fuzz_replay *uam_fuzz_replay_create(const char *path, uam_fuzz *f, FILE *out);
/* The same, but in a directory a file named X<suffix> is skipped when X is there too, for
 * each of the n suffixes: notes a fuzzer saves beside each input (fuzz_brain.py writes
 * X.info next to crash X), which would otherwise run as inputs. A FILE path always runs. */
uam_fuzz_replay *uam_fuzz_replay_create_ex(const char *path, uam_fuzz *f, FILE *out,
                                           const char *const *sidecars, size_t n_sidecars);
void             uam_fuzz_replay_destroy(uam_fuzz_replay *r);
int              uam_fuzz_replay_exit_status(const uam_fuzz_replay *r);
/* The map of the last input (or the INIT map if there were none). */
const uint8_t   *uam_fuzz_replay_last_map(const uam_fuzz_replay *r, size_t *size);
size_t           uam_fuzz_replay_count(const uam_fuzz_replay *r);

#endif /* UAM_FUZZ_H */
