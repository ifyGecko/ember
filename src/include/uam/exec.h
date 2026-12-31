/*
 * uam/exec.h - Execution: interpreter, translation cache, and run loop.
 *
 * Two parts: each hart's translator (uam_exec: its translation cache, JIT and settings,
 * hooks, passes, history and fault stop) and each machine's run state (uam_run: the harts
 * in order, the interleaving, stop and reset requests, bounds, the host bridge), which no
 * hart owns. A run takes the hart running block by block, through the same steps:
 *
 *   fire due timers -> deliver interrupts (isa->irq_take) -> handle WAIT
 *   -> look up / translate block (isa->lift, verify) -> interpret
 *   -> act on the block result (next pc, trap, fault, wait, interrupted)
 *
 * The interpreter is the reference backend: a direct implementation of the
 * semantics in docs/uam-isa.md. The JIT must agree with it. With `chain` on,
 * native code runs from one compiled block into the next while the loop above
 * would do nothing in between (no exit request, deadline not reached); see
 * src/exec/jit.h. Interrupts are taken only between dispatched blocks, so ISA
 * modules must request an exit when an interrupt may newly be taken (isa.h).
 *
 * Optional instrumentation: IR passes (pass.h) run on every new block, edge coverage
 * (uam_exec_set_coverage) is one such pass, and an exception observer sees each
 * synchronous exception before the ISA takes it (uam_exec_add_exc_hook), and an
 * interrupt observer each interrupt the ISA takes (uam_exec_add_irq_hook). Any number of
 * each (subscriber lists, common.h).
 *
 * The executor is the core's: boards, devices and tools reach it through the machine
 * and its harts (machine.h, hart.h, which also hold the vocabulary of running: stop
 * reasons, hooks and observers, traces, statistics, the history).
 *
 * Dependencies: ir.h, isa.h, cpu.h, bus.h, sched.h, pass.h, cov.h, hart.h.
 */
#ifndef UAM_EXEC_H
#define UAM_EXEC_H

#include <stdatomic.h>
#include <stdio.h>

#include "uam/brick.h"
#include "uam/bus.h"
#include "uam/calls.h"
#include "uam/cmp.h"
#include "uam/cov.h"
#include "uam/cpu.h"
#include "uam/frames.h"
#include "uam/hart.h"
#include "uam/ir.h"
#include "uam/isa.h"
#include "uam/pass.h"
#include "uam/sched.h"

/* ------------------------------------------------------------------------ */
/* Interpreter                                                               */
/* ------------------------------------------------------------------------ */

typedef enum uam_block_result_kind {
    UAM_BR_NEXT,         /* EXIT taken: continue at pc */
    UAM_BR_TRAP,         /* TRAP op: trap_class + exc */
    UAM_BR_WAIT,         /* WAIT op: resume at pc once woken */
    UAM_BR_FAULT,        /* an op faulted: exc */
    UAM_BR_INTERRUPTED,  /* exit request / deadline at an IMARK: resume at pc */
} uam_block_result_kind;

typedef struct uam_block_result {
    uam_block_result_kind kind;
    uint64_t              pc;
    uam_trap_class        trap_class;
    uam_exception         exc;
} uam_block_result;

/* Execute one block. `temps` must hold at least blk->n_temp entries. */
uam_block_result uam_interp_block(uam_cpu *cpu, const uam_block *blk,
                                  const uam_helper_table *helpers, uint64_t *temps);
/* The same for a hart on a cycle clock (REDESIGN 19.6): the stop test reads cpu->cycles
 * against icount_deadline, and every instruction advances cpu->cycles beside icount (by
 * one cycle until instruction costs exist). Built from uam_interp_block's source, whose
 * instruction-clock code it leaves as it was; nothing calls it yet. */
uam_block_result uam_interp_block_cycles(uam_cpu *cpu, const uam_block *blk,
                                         const uam_helper_table *helpers, uint64_t *temps);
/* The cycle form of a bus-timed hart (uam_hart_set_bus_timing): its accesses at their
 * offsets (ir.h, "An access's offset"). Built from the same source by interp_bus.c. */
uam_block_result uam_interp_block_bus(uam_cpu *cpu, const uam_block *blk,
                                      const uam_helper_table *helpers, uint64_t *temps);
/* The stepped interpreter's form (stepped.c, uam/stepped.h): a placed hart's block, one
 * instruction of it, as its bus cycles. The bus form hands it the blocks of such a hart. */
uam_block_result uam_interp_block_stepped(uam_cpu *cpu, const uam_block *blk,
                                          const uam_helper_table *helpers, uint64_t *temps);

/* Bus timing's due timers and sample point (uam_bus_hart below; bus_timing.c, none in the
 * hot group). uam_bus_due_at: a bus-timed hart's LD or ST (`kind` UAM_XLATE_LOAD or
 * _STORE) of `size` bytes at `addr` with `flags`, about to be made at its time
 * (cpu->cycles), which the interpreter's bus form and the JIT's bus bridges call where that
 * time is at or past the hart's deadline or an exit is requested: if the access reaches a
 * device (an I/O region, a ROMD in device mode, the unmapped device; any byte of one that
 * spans regions or pages), the timeline is brought to it and the timers due fire, in the
 * scheduler's order. RAM and ROM fire nothing, nor does an access whose translation
 * fails (it faults, reaching nothing). uam_bus_run_due: the run loop's firing of
 * due timers on a hart that samples early (bt.sample), noting each timer's deadline.
 * uam_bus_irq_stamp: a line of the hart rose (uam_cpu_irq_sink). uam_bus_irq_boundary: at
 * an interrupt boundary of a hart with bt.boundary, `T` the run's time limit (root ticks;
 * UAM_SCHED_TIME_MAX or more: none): 1 a change is held for one more instruction (the
 * sample point; an exit then requested), -1 an interrupt pending whose entry would not fit
 * before the limit (x->hold set, nothing taken: the run stops there), 0 irq_take is asked
 * as on every other hart. The snapshot's
 * record "bus/HART": uam_bus_saves whether there is one, uam_bus_save and uam_bus_restore
 * write and read it, uam_bus_clear drops what a hart holds (a restore without the record,
 * a reset). */
struct uam_exec;
struct uam_state_writer;
struct uam_state_reader;
void     uam_bus_due_at(uam_cpu *cpu, uint64_t addr, unsigned flags, unsigned size,
                        uam_xlate_kind kind);
unsigned uam_bus_run_due(struct uam_exec *x);
void     uam_bus_irq_stamp(struct uam_exec *x);
int      uam_bus_irq_boundary(struct uam_exec *x, uint64_t T);
bool     uam_bus_saves(const struct uam_exec *x);
void     uam_bus_save(const struct uam_exec *x, struct uam_state_writer *w);
void     uam_bus_restore(struct uam_exec *x, struct uam_state_reader *r);
void     uam_bus_clear(struct uam_exec *x);
/* Stalls and steals (T5; bus_timing.c). uam_bus_land: `cycles` added to the hart at its
 * cycle `at` inside the instruction it runs (a stall of the access at `at`, its wait cycles
 * after it; a steal taken there, its cycles from `at` on), noted for the poll of a hart that
 * samples early (nothing elsewhere). uam_bus_steal_boundary: the run loop's cycle
 * form at a boundary of a hart with steals armed, `T` the run's time limit (root ticks;
 * UAM_SCHED_TIME_MAX or more: none): 0 nothing due (or the hart waits), 1 taken (the loop
 * comes round, the timers due in them first), -1 they would carry the hart past the limit
 * (x->hold set, nothing taken). uam_bus_steal_woke: the hart waited until its cycle
 * `now` (the wake: the one before an interrupt's entry); a steal due by then is cut to what
 * is left of it there, one due later stays as it is (true: something is left of one).
 * uam_bus_poll_late: the cycles of the instruction that ended at the hart's cycles landed after its poll (its sample
 * point's cycle, which those before it move). */
void     uam_bus_land(struct uam_exec *x, uint64_t at, uint64_t cycles, bool stall);
int      uam_bus_steal_boundary(struct uam_exec *x, uint64_t T);
/* `cycles` more for the call just answered (call.c): a steal of the hart's cycle now, taken at
 * the boundary it stands at. False: the hart holds its most steals. */
bool     uam_bus_charge(struct uam_exec *x, uint64_t cycles);
bool     uam_bus_steal_woke(struct uam_exec *x, uint64_t now);
uint64_t uam_bus_poll_late(const struct uam_exec *x);
/* The stepped interpreter's (stepped.c): at the hart's cycle (cpu->cycles), of kind `kind`
 * (UAM_STEAL_READ, _WRITE or _OTHER), the first steal due taken if the model halts on such a
 * cycle (its cycles, which the hart's time moved by; *land where it landed: this cycle, or
 * an earlier one that is no access), else those due wait for the next cycle (0). */
uint64_t uam_bus_steal_cycle(struct uam_exec *x, unsigned kind, uint64_t *land);
/* After a block on a bus-timed hart: where its model halts on cycles that are no access
 * (UAM_STEAL_OTHER), the steals due before the hart's time (inside the instruction that
 * ended, no access after them) taken there, each where the one before ends or at its own
 * cycle if later. */
void uam_bus_steal_inside(struct uam_exec *x);
/* A call about to be offered on a bus-timed hart at its end, `cost` cycles from its start: the
 * timers due before that start, which an instruction it continues left. */
void uam_bus_reach_call(struct uam_exec *x, uint32_t cost);

/* ------------------------------------------------------------------------ */
/* Translation cache                                                         */
/* ------------------------------------------------------------------------ */

struct uam_tc_entry;

/*
 * Blocks are keyed by guest (virtual) pc, with up to a few entries per pc (processes that
 * run their own code at one address keep theirs). An entry serves a lookup while
 *   - the generation of every (physical) code page it covers is unchanged
 *     (the bus bumps it on any write to a page holding translated code),
 *   - the hart runs at the privilege level the block was translated at, and under the
 *     same code key (cpu->code_key, through `code_key`; NULL: always 0), and
 *   - if any of its code was fetched through a non-fixed mapping
 *     (uam_xlate.fixed == false), cpu->xlate_gen is unchanged - or, after it
 *     changed, its pages still translate to the physical pages it was fetched from
 *     (`page_of`; then the entry is re-stamped with the new generation), or, on a hart
 *     whose caches are kept, they were found so through kept scopes that no change has
 *     touched since (uam_cpu_keep_holds; then no page is translated). Blocks whose
 *     lift saw a failed translation are never revalidated that way (uam_tcache_insert_ex).
 * An entry whose code was written is dropped at the lookup that finds it; one of another
 * key, or whose pages translate elsewhere now, is left for the space or key it belongs
 * to; the least recently returned entry of a pc goes when the pc holds its most.
 */
/* The physical page (UAM_PAGE_MASK) a block at pc fetches page i of (0: its first
 * instruction's, 1: the next) through a translation for fetch; false if there is none.
 * *scope: that translation's scope on a hart whose caches are kept (uam_xlate.scope), 0
 * for a fixed one and on any other hart. */
typedef bool (*uam_tcache_page_fn)(void *ctx, uint64_t pc, unsigned i, uint64_t *page,
                                   uint8_t *scope);
typedef struct uam_tcache {
    struct uam_tc_entry **buckets;  /* chained hash on guest pc */
    uint32_t              n_buckets;/* power of two; doubles as blocks are added */
    bool                  kept_any; /* an entry was found through kept scopes (a kept
                                     * hart's, uam_tcache_kept): until then none can be */
    struct uam_tc_entry **recent;   /* direct-mapped by pc: entries found lately */
    uint32_t              n_blocks;
    uint32_t              gen;      /* bumped whenever a block is freed or may have gone
                                     * stale (code write); JIT block links depend on it */
    uam_bus              *bus;
    uam_tcache_page_fn    page_of;  /* optional, see above (NULL: never revalidated) */
    void                 *page_ctx;
    struct uam_tc_entry  *retired;  /* flushed, not yet freed (uam_tcache_reap) */
    const uam_cpu        *cpu;      /* the hart: its code key (cpu.h), and whether its
                                     * caches are kept (NULL: key always 0, nothing kept) */
    uint64_t              dropped;  /* stale blocks dropped at lookup (statistics) */
    /* The virtual pages mapped blocks (fetched through a non-fixed mapping) were fetched
     * from: a counting filter over (va >> page_shift, page_shift), one bit per page_shift
     * present in code_shifts (uam_tcache_code_at). */
    uint32_t             *code_count;
    uint64_t              code_shifts;
    /* Mapped blocks that are not remappable (their lift stopped at a failed fetch, so
     * they depend on a page they were not fetched from): while there are any, every
     * address may lie under code. */
    uint32_t              n_unbounded;
    /* Statistics (uam_exec_stats), counted where blocks are dropped, inserted and
     * flushed, never on a lookup that finds its block. Eight fields, 64 bytes: the
     * executor's later fields keep their places within their cache lines.
     *   remaps_held     revalidations through `page_of` after xlate_gen moved that held
     *   remaps_failed   lookups whose revalidation found no entry, and blocks not
     *                   remappable dropped after xlate_gen moved
     *   dropped_key     blocks dropped because the pc was looked up under another
     *                   privilege level or code key (none since a pc keeps several)
     *   dropped_code    blocks dropped because a code page was written
     *   replaced        blocks freed at an insert, the pc holding its most entries
     *   flushes         uam_tcache_flush calls (every block discarded)
     *   flushes_full    of those, the ones because TC_MAX_BLOCKS was reached
     *   max_blocks      the most blocks held at once */
    uint64_t              remaps_held;
    uint64_t              remaps_failed;
    uint64_t              dropped_key;
    uint64_t              dropped_code;
    uint64_t              replaced;
    uint64_t              flushes;
    uint64_t              flushes_full;
    uint64_t              max_blocks;
} uam_tcache;

uam_status uam_tcache_init(uam_tcache *tc, uam_bus *bus);
/* May a block in the cache have been fetched through a mapping that contains vaddr?
 * False only if none was (uam_cpu_xlate_changed_page). */
bool       uam_tcache_code_at(const uam_tcache *tc, uint64_t vaddr);
/* As uam_tcache_code_at without the blocks that are not remappable (n_unbounded): may a
 * block's own pages lie under vaddr? (Statistics: why a page change moved xlate_gen.) */
bool       uam_tcache_code_pages_at(const uam_tcache *tc, uint64_t vaddr);
void       uam_tcache_fini(uam_tcache *tc);
/* Returns the block for pc if present and still valid (see above). */
uam_block *uam_tcache_lookup(uam_tcache *tc, uint64_t pc, unsigned priv, uint32_t xlate_gen);
/* The entry holding blk (NULL: none), and whether, on a hart whose caches are kept, it is
 * still found where its code was fetched from with no new translation: its pages were
 * last found through kept scopes, and nothing has changed them since (uam_cpu_keep_holds).
 * A lookup of its pc, privilege level and code key now returns it (no other entry can
 * have its pages there) unless its code was written (the bus page generation). */
const struct uam_tc_entry *uam_tcache_entry_of(const uam_tcache *tc, const uam_block *blk);
bool       uam_tcache_kept(const uam_tcache *tc, const struct uam_tc_entry *e);
uam_status uam_tcache_insert(uam_tcache *tc, uam_block *blk, unsigned priv, bool mapped,
                             uint32_t xlate_gen);
/* As uam_tcache_insert; `remappable` false keeps the block from being
 * revalidated through `page_of` (it also depended on a translation that failed
 * while it was lifted, e.g. a fetch that cut it short). */
uam_status uam_tcache_insert_ex(uam_tcache *tc, uam_block *blk, unsigned priv, bool mapped,
                                uint32_t xlate_gen, bool remappable);
/* Discard every block. The blocks are retired, not freed: a block running now (the flush
 * came from something it called) reads its own IR to its end. uam_tcache_reap frees what
 * was retired, once no retired block can be running; the executor does it between
 * blocks (uam_exec_flush), and uam_tcache_fini does it too. */
void       uam_tcache_flush(uam_tcache *tc);
void       uam_tcache_reap(uam_tcache *tc);

/* ------------------------------------------------------------------------ */
/* Run loop                                                                  */
/* ------------------------------------------------------------------------ */

/* --- reset requests ------------------------------------------------------- */

/* uam_reset_kind is brick.h's. */

/* Performs a requested reset; installed by the machine (machine.h). */
typedef void (*uam_reset_fn)(void *ctx, uam_reset_kind kind);

/* --- PC hooks ---------------------------------------------------------- */

typedef struct uam_pc_hook {
    uint64_t       pc;
    uam_pc_hook_fn fn;
    void          *ctx;
} uam_pc_hook;

#define UAM_EXEC_MAX_CALLS 4u   /* uam_exec_request_call: requests waiting per processor */

/* --- host integration ----------------------------------------------------- */

/*
 * Optional bridge to the host side (host I/O, real-time pacing). A run stays
 * deterministic unless a host bridge makes it otherwise.
 */
typedef struct uam_run_host {
    /* Called every `poll_interval` executed blocks (0 = 1024): deliver pending
     * host input to devices, optionally throttle to real time. (What the run reads
     * between every two blocks first.) */
    void (*poll)(void *ctx);
    uint32_t poll_interval;
    void    *ctx;
    /* Every hart is idle and the next timer is `ticks` away (UINT64_MAX: none).
     * May block on host input. Sets *skip (<= ticks) to the virtual time to
     * advance. Returns false if nothing can ever wake a hart (deadlock). */
    bool (*idle)(void *ctx, uint64_t ticks, uint64_t *skip);
} uam_run_host;

struct uam_run;

/*
 * Bus timing's state of a hart (uam_hart_set_bus_timing; REDESIGN 23.4; bus_timing.c),
 * beside the offsets of its accesses (ir.h):
 *   - due timers: a device access of a bus-timed hart first fires the timers due at its
 *     time (uam_bus_due_at, from the interpreter's bus form and the JIT's bus bridges),
 *     `firing` and `firing_when` saying, while a callback runs, that a timer fires and
 *     its deadline (root ticks);
 *   - the sample point: `sample` the cycles before an instruction's end at which the
 *     hart last samples its interrupt lines (isa.h, irq_sample, read at sealing; 0: at
 *     the end, and then nothing below is kept). A line that rises is stamped with the time
 *     of the change in the hart's cycles (`stamp`, the latest since the last interrupt
 *     boundary: an access's time, or the first cycle at which the timer that made it was
 *     due); at the boundary (uam_bus_irq_boundary) a stamp past the end less the sample point
 *     holds the change for one more instruction (`held`, until the hart's count passes
 *     `held_icount`): the interrupt is not taken there and an exit is requested, so that
 *     the next block runs one instruction. A pending stamp and a hold are state of the
 *     hart, saved as the record "bus/HART" only when there is one (snapshot.c);
 *   - stalls and steals (T5): `allow`, the most cycles one call into a device can add to
 *     the hart inside an instruction, the sum of what the machine's devices declared
 *     (uam_device_max_stall; the time limit's rule adds it for each access of an
 *     instruction, with what the further calls of an access the bus serves in pieces add,
 *     `acc`, run.c, limit_rule); `halts`, the kinds of cycle a steal halts the hart
 *     on (isa.h, steal_halts, read at sealing); the steals armed and not yet taken
 *     (uam_hart_steal: `steal`, in the order armed, each from a cycle of the hart, and
 *     `steal_total`, their cycles); and, on a hart that samples early, where the stalls
 *     and steals of the instruction that just ended landed (`land`, of the instruction
 *     `land_icount`), which move its poll when they land at or before it. A steal not
 *     taken and the landings of an instruction whose boundary is not passed are state of
 *     the hart, in the same record;
 *   - the entries (REDESIGN 23.18, closed): `entry`, `exc` and `reset`, the most cycles the
 *     accesses an interrupt's, an exception's and a requested reset's entry make can add
 *     (the ISAs' counts, isa.h entry_accesses, times `any`, read at sealing; on a cost
 *     table only); at the boundary (uam_bus_irq_boundary) an interrupt whose entry would
 *     not fit before the time limit is held there, the run stopping short of the limit
 *     (x->hold), as a steal's is; an instruction that may raise an exception runs only
 *     where it fits with `exc` (run.c, limit_rule), and a fetch fault and a reset are held
 *     at their boundary as an interrupt is (run.c, boundary_held).
 *     `boundary`: sample or entry, so that a hart with neither tests one byte at its
 *     interrupt boundary.
 */
#define UAM_BUS_STEALS 8u    /* steals a hart holds at once (uam_hart_steal) */
#define UAM_BUS_LANDS  16u   /* landings an instruction notes (more: merged into the last) */
typedef struct uam_bus_span { uint64_t at, cycles; } uam_bus_span;
typedef struct uam_bus_hart {
    uint32_t sample;
    bool     firing, stamped, held;
    bool     boundary;   /* sample or entry: the run loop's interrupt boundary asks here */
    uint64_t firing_when, stamp, held_icount;
    /* T5: stalls and steals (all 0 on a machine that declares and steals nothing) */
    uint64_t allow;
    uint8_t  halts, n_steal, n_land;
    uint16_t land_stall;   /* bit i: landing i is a stall's (else a steal's) */
    uint64_t steal_total, land_icount;
    uam_bus_span steal[UAM_BUS_STEALS];
    uam_bus_span land[UAM_BUS_LANDS];
    /* The entries (REDESIGN 23.18): the most cycles an entry can add to a hart on a cost
     * table, its ISA's accesses (isa.h, entry_accesses) each with `any` (0 elsewhere, and
     * where the machine declares nothing): an interrupt's (`entry`), an exception's (`exc`:
     * the time limit's rule adds it to an instruction that may raise one, run.c), and a
     * requested reset's (`reset`: every hart of the machine reset twice, run_loop.inc). */
    uint64_t entry, exc, reset;
    /* Accesses the bus serves in pieces (REDESIGN 23.18): the most cycles one access of
     * 2^i bytes adds to a hart on a cost table, `acc[k][i]`, k a read, a write, or a read
     * and a write (an AMO's, a CAS's; bus.h UAM_BUS_CALLS_*): `allow` for its first call
     * into a device and, for each further call into a declaring device, that device's
     * declaration (clock_node.c, at sealing); `any`, the most of a read's or a write's up to
     * its ISA's widest access (isa.h, widest_access): an entry's, a helper's or a system
     * register op's access. All 0 where `allow` is. */
    uint64_t acc[3][4], any;
} uam_bus_hart;

/*
 * The translator: one per hart, allocated with its processor. It turns the hart's guest
 * code into blocks and runs them (run_loop), with what is the hart's own: its translation
 * cache and JIT and their settings, its hooks, passes and observers, its history and
 * traces, the requests made of it alone (a fault stop, deferred calls) and the
 * translation counters of the statistics. What runs the harts of a machine is its run
 * state (uam_run, below).
 */
typedef struct uam_exec {
    uam_cpu         *cpu;
    uam_sched       *sched;
    struct uam_run  *run;             /* the run state of the hart's machine (uam_run_add) */
    uam_tcache       tc;
    uam_builder      b;
    uint64_t        *temps;
    uint32_t         temps_cap;
    uint32_t         max_block_insns;
    bool             verify;          /* run the IR verifier on every new block */
    bool             optimize;        /* run uam_optimize on every new block (default on) */
    bool             use_jit;         /* compile blocks to native code when available */
    bool             chain;           /* JIT: jump straight from block to block (default on) */
    struct uam_jit  *jit;             /* native backend, or NULL (interpreter only) */
    uint32_t         seen_dgen;             /* dtlb is flushed when this falls behind */
    uint32_t         seen_wgen;             /* ... its entries for stores when this one does */
    /* cpu->xlate_gen when the machine's snapshot baseline was set: a restore to that
     * baseline that finds it unchanged keeps the processor's translations (snapshot.c). */
    uint32_t         base_xgen, base_xpages;   /* and cpu->xlate_pages */
    unsigned         trace;           /* enum uam_trace_flag */
    FILE            *trace_out;
    uint64_t         trace_lo, trace_hi;  /* UAM_TRACE_BLOCKS: only pcs in [lo, hi) (hi=0: all) */
    uint64_t         trace_after;     /* UAM_TRACE_BLOCKS: only once icount >= this */
    uam_exec_stats   stats;           /* its own; idle_ticks and resets are the run state's */

    /* PC hooks */
    uam_pc_hook     *hooks;
    uint32_t         n_hooks, cap_hooks;
    uint64_t         hook_filter[16];     /* 1024-bit pre-filter on hashed pcs */
    bool             hook_fired;          /* hooks already ran for (pc, icount) below */
    uint64_t         hook_fired_pc, hook_fired_icount;

    /* IR passes (pass.h), in registration order */
    const uam_pass **passes;
    uint32_t         n_passes, cap_passes;
    /* edge coverage (uam_exec_set_coverage): the pass the executor owns */
    uam_cov_pass    *cov_pass;
    /* compare instrumentation (uam_exec_set_cmp): the pass, and the state CMPLOG reports
     * to while attached (cpu->cmp) */
    uam_cmp_pass    *cmp_pass;
    uam_cmp_state   *cmp_state;
    /* call tracking (uam_exec_set_frames, frames.h): the pass the executor owns */
    struct uam_frame_pass *frame_pass;
    /* exception and interrupt observers (subscriber lists of uam_exc_hook_fn and
     * uam_irq_hook_fn) */
    uam_subs         exc_hooks;
    uam_subs         irq_hooks;

    /* fault-loop detection */
    bool             last_fetch_fault_valid;
    uint64_t         last_fetch_fault_pc, last_fetch_fault_icount;

    /* uam_exec_request_fault_stop, uam_exec_request_stop_at_fault */
    bool             fault_stop;
    bool             call_on;        /* a trap may be a call someone wants to hear of (below) */
    bool             call_left;      /* the block that ended with a failed helper left for an
                                      * answered call (uam_cpu_offer_call): no exception */
    uint64_t        *fault_stop_pc;
    uam_stop_reason  fault_stop_why;
    /* uam_exec_request_call */
    uam_pc_hook      calls[UAM_EXEC_MAX_CALLS];   /* .pc unused */
    uint32_t         n_calls;

    /* uam_exec_set_history: a ring of the last hist_cap events (hist == NULL: off) */
    struct uam_hist_entry *hist;
    uint32_t         hist_cap, hist_n, hist_pos;

    /* A hart on a cycle clock: the most instructions (n_guest) of a block it translated,
     * and so of any block a chained jump enters (run.c, bound_by_blocks). */
    uint32_t         max_guest;
    /* A hart on a cost table (b.costs), whose time limit is the end of its instructions
     * (run.c, limit_rule; REDESIGN 22.17): the most cycles an instruction of a block it
     * translated can take, every dynamic cost taken (and so of any block a chained jump
     * enters); and, after a run that stopped at the time limit before an instruction that
     * would have ended past it, the root tick that instruction would end at (0: not so). */
    uint64_t         max_cost;
    uint64_t         hold;
    /* Bus timing's state of the hart (bus_timing.c; all 0 on a hart without it). Last: no
     * offset anything reads moves. */
    uam_bus_hart     bt;
    /* The instruments that answer the hart's calls (calls.h), in the order placed: their
     * uam_calls in ctx. call_on (above) is what `deliver` tests: one is placed, or calls are
     * traced (uam_exec_calls_changed). */
    uam_subs         call_subs;
} uam_exec;

/*
 * The run state: one per machine. It runs the machine's harts, interleaved in slices of
 * `quantum` instructions on the machine's one clock (time advances while any hart runs;
 * idle skips happen only when every one waits), and holds what is the machine's and no
 * hart's: stop and reset requests and the reset handler, the bounds on time and on
 * stalls, the host bridge, the instructions retired, where the interleaving stands, and
 * the idle and reset counters of the statistics. Where the interleaving stands (slice_*)
 * is machine state: a run that stops mid-slice resumes there, so splitting a run into
 * several - or saving and restoring a snapshot in between - interleaves exactly as one
 * run would. Harts on cycle clocks take turns in rounds of `quantum` root ticks instead
 * (run.c), each to its own time's barrier.
 */
typedef struct uam_run {
    /* Read between every two blocks, so together at the start. */
    /* Set by uam_run_stop, possibly from a signal handler or (step 9) another thread: a
     * lock-free atomic. The run loop reads it with relaxed loads (uam_run_stop_asked), a
     * plain load on both hosts: a stale read only puts the stop off to the next look, and
     * nothing it guards is read on the strength of it. uam_run_stop stores it with release
     * after stop_status; uam_machine_stop_pending reads it with acquire. */
    _Atomic bool     stop_request;
    bool             smp_resync;     /* a snapshot was restored mid-slice: resume from slice_* */
    bool             reset_request;
    uint32_t         blocks_since_poll;
    bool             host_input;     /* a world of several machines: host input may have
                                      * reached the machine (hostloop.c; its runner wakes it) */
    uam_run_host     host;
    /* The rest. */
    int64_t          stop_status;    /* status from uam_run_stop / TRAP HALT */
    uam_reset_kind   reset_kind;     /* the widest kind requested (uam_run_request_reset);
                                      * which domains: each domain's own (machine.c) */
    uam_reset_fn     reset_fn;
    void            *reset_ctx;
    uam_sched       *sched;          /* the machine's clock: it counts the running hart's
                                      * instructions, and stands still between runs */
    uam_exec       **harts;          /* every hart's translator, in the order placed */
    uint32_t         n_harts, quantum;
    uam_cpu         *running;        /* the processor running (NULL: none) */
    uam_cpu         *switched_in;    /* the last processor isa->switch_in was called for
                                      * (NULL at the start of a run of several) */
    uint64_t         retired;        /* instructions all processors retired */
    uint32_t         slice_cpu;      /* the processor whose slice is current */
    uint64_t         slice_left;     /* instructions left in it (0: a fresh slice); harts on
                                      * cycle clocks: the round's end tick (0: not begun) */
    bool             round_ran;      /* a processor has run in the current round */
    uint64_t         fire_floor;     /* several harts on cycle clocks: the floor at the last
                                      * point between turns, or the end of the last idle's
                                      * skip (every passive timer before it fired:
                                      * uam_machine_settled, clock.h) */
    uint64_t         slice_base;     /* the running processor's icount when slice_left was set */
    bool             in_run;         /* inside uam_run_harts */
    /* Bounds on virtual time, which (unlike icount) advances while the harts
     * wait. Both are deterministic: no host time is involved.
     *   max_time:  stop with UAM_STOP_TIME_LIMIT once uam_sched_now() reaches
     *              this absolute tick (0 = only at UAM_SCHED_TIME_MAX).
     *   max_stall: after this many consecutive stall rounds - an idle skip
     *              to the next timer, or a uam_sched_run_due that left timers
     *              due - without a single instruction retiring on any hart, the
     *              timers are taken to be unable to wake a hart (a WAIT whose
     *              interrupt line is not wired, say). Waiting harts then
     *              block on host input through host.idle(ticks = UINT64_MAX)
     *              instead of skipping time; if nothing could deliver input
     *              (no host bridge, or it reports a deadlock), and for a
     *              timer storm, the run stops with UAM_STOP_LIVELOCK.
     *              0 = never. Default UAM_DEFAULT_MAX_STALL (hart.h). */
    uint64_t         max_time;
    uint64_t         max_stall;
    uint64_t         stall, stall_icount;
    uint64_t         hub_until;      /* a replayed link node's hub, which kept time, granted it
                                      * up to here (record.c); 0: none */
    /* statistics (uam_exec_stats' idle_ticks and resets) */
    uint64_t         idle_ticks, resets;
    const char      *machine_name;   /* its machine's, which uam_origin reports (NULL: none) */
    uam_cpu         *ended_by;       /* the processor whose turn ended the last run (NULL: no one
                                      * hart's, uam_machine_ended_by) */
    uint64_t         sleep_to;       /* harts that wait with nothing armed go on to this tick (a
                                      * run until a wait passes, wait.c; a replay's end,
                                      * record.c) instead of ending the run; 0: none */
    uint64_t         hook_stops;     /* hooks and requested calls that stopped a run, ever: a
                                      * hook of ember's own that stops tells whether another
                                      * did at the same arrival (wait.c) */
} uam_run;

/* Inside a call's handler (calls.h): no snapshot, no run. */
static inline bool uam_run_in_call(const uam_run *r)
{
    for (uint32_t i = 0; i < r->n_harts; i++)
        if (r->harts[i]->call_subs.depth)
            return true;
    return false;
}

/* After a run that stopped with UAM_STOP_TIME_LIMIT: 0 if it stood at its time limit; else
 * a hart on a cost table stopped short of it, before an instruction that would have ended
 * past it (REDESIGN 22.17), and this is the least root tick such an instruction would end
 * at: a later run reaches past that limit only if its own reaches this tick. */
static inline uint64_t uam_run_hold(const uam_run *r)
{
    uint64_t h = 0;
    for (uint32_t i = 0; i < r->n_harts; i++) {
        const uint64_t v = r->harts[i]->hold;
        if (v && (!h || v < h))
            h = v;
    }
    return h;
}

uam_status      uam_exec_init(uam_exec *x, uam_cpu *cpu, uam_sched *sched);
void            uam_exec_fini(uam_exec *x);
/* Bind the executor and its processor to `bus` (the hart's address space), before it
 * runs: cpu->bus, the translation cache and the code-write subscription move to it, and
 * what was translated or cached for the other bus goes. */
uam_status      uam_exec_set_bus(uam_exec *x, uam_bus *bus);

/* A run state over the clock `sched`, with no hart yet; uam_run_fini frees what it
 * allocated (not the harts). The clock stands still from here (now kept) until a run. */
void            uam_run_init(uam_run *r, uam_sched *sched);
/* Set the clock to `now`, counting on from there with the hart running, if any (a
 * snapshot restored). */
void            uam_run_set_now(uam_run *r, uint64_t now);
void            uam_run_fini(uam_run *r);
/* Add hart x (its translator, initialised) as the next hart r runs. */
uam_status      uam_run_add(uam_run *r, uam_exec *x);
/* Run the harts until something stops them. max_insns (every hart's instructions
 * together) = 0 means no limit. */
uam_stop_reason uam_run_harts(uam_run *r, uint64_t max_insns);
/* The same for a machine whose harts count on cycle clocks (run_cycles.c): the run loop's
 * cycle form, the clock following the hart's time; several harts take turns in rounds of
 * `quantum` root ticks (run.c). */
uam_stop_reason uam_run_harts_cycles(uam_run *r, uint64_t max_insns);
/* Request a stop. Safe to call from a device, a hook, or a signal handler. From
 * a device or a hook whichever hart runs stops at the next instruction boundary. So it
 * does for a signal handler under the interpreter; native code learns of a request made
 * behind its back when it next comes back to the run loop, at a block boundary at
 * most a few thousand blocks on. */
void            uam_run_stop(uam_run *r, int64_t status);
/* Whether a stop is asked: the run loop's look, relaxed (stop_request above). */
static inline bool uam_run_stop_asked(const uam_run *r)
{
    return atomic_load_explicit(&r->stop_request, memory_order_relaxed);
}
/*
 * For a data access the bus refused on purpose (a guard, guard.h), made while x's
 * processor runs: stop the run with UAM_STOP_GUARD instead of delivering the
 * exception the access raises. cpu->pc is then the faulting instruction (as for an
 * exception observer's stop: resuming re-executes it), also stored in *pc_out if
 * pc_out is not NULL. If the block ends without an exception (the access's failure
 * was absorbed, or it came from a device between instructions), the run stops at
 * the next instruction boundary instead. A request made outside uam_run_harts is
 * dropped when the next run starts.
 */
void            uam_exec_request_fault_stop(uam_exec *x, uint64_t *pc_out);
/* The same with another stop reason (UAM_STOP_UNMAPPED: the --unknown-mmio stop policy). */
void            uam_exec_request_stop_at_fault(uam_exec *x, uint64_t *pc_out, uam_stop_reason why);
/*
 * Call fn, as a PC hook is called, at the next instruction boundary of x's processor:
 * made while that processor runs (from a bus watch, a device), the instruction executing
 * now completes first, and fn then sees precise state with pc the next instruction to
 * run. fn returning UAM_HOOK_STOP makes uam_run_harts return UAM_STOP_HOOK there. A request
 * for an fn and ctx already waiting changes nothing; up to UAM_EXEC_MAX_CALLS different
 * ones wait per processor and are called in the order they were made (a further one
 * replaces the last). If the instruction raises an exception, fn is called once the
 * handler is entered; if the run ends first (a stop at that instruction), fn is called
 * before uam_run_harts returns, so no request outlives its run. A request made outside
 * uam_run_harts is dropped when the next run starts; uam_exec_cancel_call withdraws one.
 * For acting on a data access once it has happened (rules.h).
 */
void            uam_exec_request_call(uam_exec *x, uam_pc_hook_fn fn, void *ctx);
void            uam_exec_cancel_call(uam_exec *x, uam_pc_hook_fn fn, void *ctx);

/* Request a reset at the next instruction boundary of whichever hart runs. uam_run_harts
 * performs it through the reset handler and keeps running; without a handler it returns
 * UAM_STOP_RESET. */
void            uam_run_request_reset(uam_run *r, uam_reset_kind kind);
void            uam_run_set_reset_handler(uam_run *r, uam_reset_fn fn, void *ctx);
/* The host bridge (NULL: none). */
void            uam_run_set_host(uam_run *r, const uam_run_host *host);

/* PC hooks. Several hooks may share a pc; they run in insertion order.
 * Adding or removing a hook discards translated code. */
uam_status      uam_exec_add_pc_hook(uam_exec *x, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool            uam_exec_remove_pc_hook(uam_exec *x, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool            uam_exec_has_pc_hook(const uam_exec *x, uint64_t pc);

/*
 * Edge coverage. Instrument the given sites (copied; see cov.h) and count into
 * `state`, which must stay valid while coverage is on; cpu->cov points at it.
 * sites = NULL / n = 0 or state = NULL turns coverage off. Every call replaces the
 * previous configuration and discards translated code. With coverage off no block
 * contains COV, so runs are exactly as without this feature. The map is not part of
 * any snapshot. On UAM_ERR_INVALID (two sites at one pc) err says why and coverage
 * is off.
 */
uam_status      uam_exec_set_coverage(uam_exec *x, const uam_cov_site *sites, size_t n,
                                      uam_cov_state *state, char *err, size_t errlen);
/* Block mode (uam_cov_pass_create_blocks): a site at every block start. NULL turns
 * coverage off. */
uam_status      uam_exec_set_block_coverage(uam_exec *x, uam_cov_state *state);
/*
 * Block mode with options (uam_cov_pass_create_blocks_ex, cov.h): the map's mask in the
 * site operands, pc ranges, and splits. With o->contexts, state->contexts is set: a block
 * that resumes mid-way (the hart stopped inside it: a timer came due, a hook) does not
 * count, and an interrupt taken where a covered block is next keeps the interrupted
 * code's history apart from the handler's (uam_cov_irq_ctx, cpu.h).
 */
uam_status      uam_exec_set_block_coverage_ex(uam_exec *x, uam_cov_state *state,
                                               const uam_cov_block_opts *o);

/* The hart's coverage, or its compare logging, in a group (cov.h; 0 where it is turned on):
 * nothing where it is off or in that group already, else translated code is discarded. */
void            uam_exec_set_coverage_group(uam_exec *x, unsigned group);
void            uam_exec_set_cmp_group(uam_exec *x, unsigned group);

/* An exception return ran (COV with UAM_COV_ERET): the next COV may restore a context. */
void            uam_cov_eret(uam_cov_state *s);
/* COV with state->pending set (uam_cov_count otherwise): a resume or a split skipped,
 * an interrupt context restored after an exception return, then the count. */
void            uam_cov_count_slow(uam_cov_state *s, uint64_t pc, uint32_t a, uint32_t b);
/* The next COV, if at `pc`, does not count (a block entered mid-way). */
void            uam_cov_skip_at(uam_cov_state *s, uint64_t pc);
/* An interrupt was taken with `from_pc` next: save the history, start the handler's. */
void            uam_cov_irq_enter(uam_cov_state *s, uint64_t from_pc);

/*
 * Compare instrumentation (cmp.h): the compare pass on every block translated from now on,
 * and cpu->cmp = s, which CMPLOG reports to. NULL turns it off. Either way translated code
 * is discarded; with it off no block contains CMPLOG, so runs are exactly as without
 * this feature. The state is not part of any snapshot.
 * uam_exec_cmp_attach detaches the state (cpu->cmp = NULL) or attaches it again, without
 * retranslating: while detached, a CMPLOG costs a load and an untaken branch.
 */
uam_status      uam_exec_set_cmp(uam_exec *x, uam_cmp_state *s);
void            uam_exec_cmp_attach(uam_exec *x, bool on);

/* Add an exception observer (uam_exc_hook_fn) or an interrupt observer (uam_irq_hook_fn):
 * any number, called in the order added (how their verdicts combine: next to the types).
 * add returns the id to remove with (>= 0), or -1 when out of memory; each user removes
 * only what it added. Removing from inside an observer is safe (common.h). */
int             uam_exec_add_exc_hook(uam_exec *x, uam_exc_hook_fn fn, void *ctx);
void            uam_exec_remove_exc_hook(uam_exec *x, int id);
int             uam_exec_add_irq_hook(uam_exec *x, uam_irq_hook_fn fn, void *ctx);
void            uam_exec_remove_irq_hook(uam_exec *x, int id);
/* Add an observer of the processor's system register accesses, interrupt input lines,
 * exceptions and interrupt entries (uam_cpu_observer in cpu.h; any number, called in
 * the order added). The struct must outlive the subscription. Returns the id, or -1. */
int             uam_exec_add_cpu_observer(uam_exec *x, const uam_cpu_observer *obs);
void            uam_exec_remove_cpu_observer(uam_exec *x, int id);

/*
 * Execution history, for "how did it get here": a ring of the processor's last n events
 * (blocks it entered, exceptions it took, interrupt handlers it entered), off (n = 0) by
 * default. While it is on, native code is not chained, so that every block is seen; spin
 * loops whose passes the executor skips (spin.h) appear once per round of the run loop.
 * Not snapshot state.
 */
uam_status      uam_exec_set_history(uam_exec *x, uint32_t n);
void            uam_exec_history_clear(uam_exec *x);
/* Copy up to max entries, oldest first, into out; returns how many. */
size_t          uam_exec_history(const uam_exec *x, uam_hist_entry *out, size_t max);
/* Print the history: a heading, then one line per event, each starting with prefix. */
void            uam_exec_history_print(const uam_exec *x, FILE *out, const char *prefix);

/*
 * Calls answered (calls.h; exec/call.c). An instrument of type "calls": the harts it covers,
 * its configuration and how many calls it answered.
 */
typedef struct uam_calls {
    uam_instrument   base;
    uint32_t         lo, hi;    /* its harts, by index; of those the ones whose ISA has calls */
    uam_calls_config cfg;
    uint64_t         answered;
} uam_calls;
/* `deliver` asks here first where x->call_on: true if the exception is not to be delivered,
 * as an instrument answered the call it is (the hart stands behind it), or broke the
 * handler's contract (a line, and the run stops with UAM_STOP_ERROR). */
bool            uam_exec_offer_call(uam_exec *x, const uam_exception *exc);
/* call_subs or the trace flags changed. */
void            uam_exec_calls_changed(uam_exec *x);

/* Whether x has an instrument: a pc hook, a pass (coverage, compare logging and call
 * tracking among them), an exception, interrupt or processor observer, or a history. */
bool            uam_exec_instrumented(const uam_exec *x);

/* The fit rule of a pass placed on a sealed world's hart (seal.c): UAM_ERR_INVALID, with a
 * "fit:" error line, if cpu's ISA declares an IR profile p does not know; UAM_OK otherwise,
 * and always before sealing (which checks every pass placed by then). */
uam_status      uam_fit_pass(const uam_cpu *cpu, const uam_pass *p);

/* Discard every translation of x's processor: blocks are translated again, through the
 * current hooks and passes, when next reached. Safe at any time, also from something the
 * running block called (a device, a helper, a watch): the rest of that block runs as it was
 * translated, and its memory is freed once the run loop is between blocks (at once when x
 * is not running). */
void            uam_exec_flush(uam_exec *x);

/* Run x's processor on the native JIT backend (on) or the interpreter (off). Returns
 * whether the JIT is on: false (and the interpreter stays) when code generation is
 * unavailable on this host. Call after uam_exec_init, before running. */
bool            uam_exec_set_jit(uam_exec *x, bool on);
/* Hand the JIT, if there is one, where its helper bridge counts calls (the hart's
 * helper_calls, uam_machine_count_helpers; NULL: not counting). */
void            uam_exec_set_helper_calls(uam_exec *x, uint64_t *counts);

/* A kept hart's scope state (cpu.h, dtlb_scope; cpu.c): allocated at sealing; a data-TLB
 * fill notes its entry's scope before it writes the entry (s: the set, idx: the index in
 * its array); a set handed to another privilege class is emptied with its entries. */
uam_status uam_cpu_keep_alloc(uam_cpu *cpu);
void       uam_cpu_keep_note(uam_cpu *cpu, unsigned s, bool write, unsigned idx, unsigned scope);
void       uam_cpu_keep_set_flushed(uam_cpu *cpu, unsigned s);
/* Translated code on a kept hart (the translation cache, REDESIGN 18.2.3): a block whose
 * pages were found, now, where its code was fetched from, through translations of scopes
 * sc0 and sc1 (sc1 0: one page), records uam_cpu_keep_stamp and xlate_gen. Later, while
 * uam_cpu_keep_holds, every change of translation since has been a scoped change of other
 * scopes, so its pages still translate there: it needs no new translation. False for a
 * scope 0, and after any other change (full, page, a page that appeared) until a block is
 * found anew. */
uint64_t   uam_cpu_keep_stamp(const uam_cpu *cpu);
bool       uam_cpu_keep_holds(const uam_cpu *cpu, unsigned sc0, unsigned sc1, uint64_t stamp,
                              uint32_t gen);

#endif /* UAM_EXEC_H */
