/*
 * uam/exec.h - Execution: interpreter, translation cache, and run loop.
 *
 * The executor drives one hart. Each block goes through the same steps:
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
 * Dependencies: ir.h, isa.h, cpu.h, bus.h, sched.h, pass.h, cov.h.
 */
#ifndef UAM_EXEC_H
#define UAM_EXEC_H

#include <stdio.h>

#include "uam/bus.h"
#include "uam/cmp.h"
#include "uam/cov.h"
#include "uam/cpu.h"
#include "uam/frames.h"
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

/* ------------------------------------------------------------------------ */
/* Translation cache                                                         */
/* ------------------------------------------------------------------------ */

struct uam_tc_entry;

/*
 * Blocks are keyed by guest (virtual) pc. A block stays valid while
 *   - the generation of every (physical) code page it covers is unchanged
 *     (the bus bumps it on any write to a page holding translated code),
 *   - the hart runs at the privilege level the block was translated at, and under the
 *     same code key (cpu->code_key, through `code_key`; NULL: always 0), and
 *   - if any of its code was fetched through a non-fixed mapping
 *     (uam_xlate.fixed == false), cpu->xlate_gen is unchanged - or, after it
 *     changed, the `remap` callback confirms that the block's pages still
 *     translate to the same physical pages (then the block is kept and
 *     re-stamped with the new generation). Blocks whose lift saw a failed
 *     translation are never revalidated that way (uam_tcache_insert_ex).
 * Stale blocks are dropped lazily at lookup.
 */
typedef bool (*uam_tcache_remap_fn)(void *ctx, const uam_block *blk);
typedef struct uam_tcache {
    struct uam_tc_entry **buckets;  /* chained hash on guest pc */
    uint32_t              n_buckets;/* power of two; doubles as blocks are added */
    struct uam_tc_entry **recent;   /* direct-mapped by pc: entries found lately */
    uint32_t              n_blocks;
    uint32_t              gen;      /* bumped whenever a block is freed or may have gone
                                     * stale (code write); JIT block links depend on it */
    uam_bus              *bus;
    uam_tcache_remap_fn   remap;    /* optional, see above */
    void                 *remap_ctx;
    struct uam_tc_entry  *retired;  /* flushed, not yet freed (uam_tcache_reap) */
    const uint64_t       *code_key; /* the hart's code key (NULL: always 0); the executor
                                     * points it at cpu->code_key */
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
} uam_tcache;

uam_status uam_tcache_init(uam_tcache *tc, uam_bus *bus);
/* May a block in the cache have been fetched through a mapping that contains vaddr?
 * False only if none was (uam_cpu_xlate_changed_page). */
bool       uam_tcache_code_at(const uam_tcache *tc, uint64_t vaddr);
void       uam_tcache_fini(uam_tcache *tc);
/* Returns the block for pc if present and still valid (see above). */
uam_block *uam_tcache_lookup(uam_tcache *tc, uint64_t pc, unsigned priv, uint32_t xlate_gen);
uam_status uam_tcache_insert(uam_tcache *tc, uam_block *blk, unsigned priv, bool mapped,
                             uint32_t xlate_gen);
/* As uam_tcache_insert; `remappable` false keeps the block from being
 * revalidated through `remap` (it also depended on a translation that failed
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

typedef enum uam_stop_reason {
    UAM_STOP_NONE,
    UAM_STOP_REQUEST,     /* uam_exec_stop() (e.g. test finisher device) */
    UAM_STOP_HALT,        /* TRAP HALT */
    UAM_STOP_DEBUG,       /* TRAP DEBUG */
    UAM_STOP_INSN_LIMIT,  /* instruction budget exhausted */
    UAM_STOP_DEADLOCK,    /* WAIT with no pending interrupt, no timer and no host input */
    UAM_STOP_ERROR,       /* internal error (bad IR, lift failure) */
    UAM_STOP_FAULT_LOOP,  /* a fetch fault re-raised itself with no progress */
    UAM_STOP_HOOK,        /* a PC hook returned UAM_HOOK_STOP (breakpoint) */
    UAM_STOP_RESET,       /* reset requested and no reset handler installed */
    UAM_STOP_TIME_LIMIT,  /* virtual time reached max_time or UAM_SCHED_TIME_MAX */
    UAM_STOP_LIVELOCK,    /* timers keep firing, no instruction retires, nothing else can wake the hart */
    UAM_STOP_EXC_HOOK,    /* the exception observer returned UAM_HOOK_STOP */
    UAM_STOP_IRQ_HOOK,    /* the interrupt observer returned UAM_HOOK_STOP */
    UAM_STOP_GUARD,       /* uam_exec_request_fault_stop: a guarded access (guard.h) */
    UAM_STOP_UNMAPPED,    /* uam_exec_request_stop_at_fault: an access nothing decodes */
} uam_stop_reason;

const char *uam_stop_reason_str(uam_stop_reason r);
/* "load-fault", "trap", ...: the name the traces and the replay verdicts give a kind. */
const char *uam_exc_kind_str(uam_exc_kind k);

enum uam_trace_flag {
    UAM_TRACE_BLOCKS = 1u << 0,  /* each executed block's pc (see trace_lo/hi/after) */
    UAM_TRACE_IR     = 1u << 1,  /* IR of each translated block */
    UAM_TRACE_EXC    = 1u << 2,  /* exceptions, interrupts and resets */
    /* 1u << 3: was UAM_TRACE_POLL. TODO: a trace that detects device polling loops of
     * any shape (see the TODO at the end of src/exec/spin.c). */
};

typedef struct uam_exec_stats {
    uint64_t blocks_translated;
    uint64_t blocks_executed;
    uint64_t exceptions;
    uint64_t interrupts;
    uint64_t idle_ticks;
    uint64_t resets;
    uint64_t hooks;              /* PC hook invocations */
    uint64_t blocks_native;      /* executed via the JIT */
    uint64_t blocks_compiled;    /* compiled to native code */
    uint64_t blocks_interp;      /* marked to run interpreted */
    uint64_t blocks_chained;     /* native blocks entered straight from another (no dispatch) */
    /* translation cost */
    uint64_t translate_ns;       /* host time spent translating (lift, verify, optimize, compile) */
    uint64_t ir_ops_lifted;      /* IR instructions as lifted */
    uint64_t ir_ops_final;       /* IR instructions after the optimizer and passes */
    uint64_t code_bytes;         /* native code emitted by the JIT */
    /* JIT slow paths taken (calls from native code into C) */
    uint64_t jit_eval_calls;     /* pure ops evaluated by the shared C evaluator */
    uint64_t jit_load_calls;     /* loads through the bridge (data-TLB miss, MMIO, special) */
    uint64_t jit_store_calls;    /* stores through the bridge */
    /* What translation changes cost (the slow paths that count them) */
    uint64_t jit_dtlb_fills;     /* data-TLB entries made after a bridge access */
    uint64_t jit_epochs;         /* times the JIT's link epoch moved (every link dropped) */
    uint64_t blocks_dropped;     /* stale blocks dropped at lookup (uam_tcache.dropped) */
    uint64_t dtlb_flushes;       /* data-TLB flushes, whole or one set (uam_cpu.dtlb_flushes) */
    uint64_t xlate_changes;      /* uam_cpu_xlate_changed calls (uam_cpu.xlate_gen) */
} uam_exec_stats;

/* --- reset requests ------------------------------------------------------- */

typedef enum uam_reset_kind {
    UAM_RESET_SYSTEM,  /* whole machine: devices and harts (RAM is preserved) */
    UAM_RESET_CPU,     /* the hart only */
} uam_reset_kind;

/* Performs a requested reset; installed by the machine (machine.h). */
typedef void (*uam_reset_fn)(void *ctx, uam_reset_kind kind);

/* --- PC hooks ---------------------------------------------------------- */

typedef enum uam_hook_action {
    UAM_HOOK_CONTINUE,  /* run on (from cpu->pc, which the hook may have changed) */
    UAM_HOOK_STOP,      /* return UAM_STOP_HOOK from uam_exec_run */
} uam_hook_action;

/*
 * Called when the hart arrives at `pc`, before that instruction executes, with
 * the architectural state precise (all earlier instructions retired). The hook
 * may read and write registers and memory, change cpu->pc (to emulate a
 * function, say), or stop the run. On an instruction that continues the one before
 * it (UAM_IMARK_CONT) a hook works where the hardware has that boundary too and the
 * ISA carries the group's state across it (a Thumb instruction in an IT block, the
 * instruction after x86 STI or MOV SS or Z80 EI): the hook sees the instructions
 * before it done (x86, Z80: interrupts still held off; ARM may take one there, IT
 * state saved, as the hardware may). Elsewhere (a MIPS delay slot, AVR after SEI, the
 * 8051 after an IE/IP write, Z80 behind a prefix) translating that code fails with an
 * error naming the pc and the instruction to hook instead, rather than the hook never
 * firing.
 */
typedef uam_hook_action (*uam_pc_hook_fn)(void *ctx, uam_cpu *cpu, uint64_t pc);

typedef struct uam_pc_hook {
    uint64_t       pc;
    uam_pc_hook_fn fn;
    void          *ctx;
} uam_pc_hook;

#define UAM_EXEC_MAX_CALLS 4u   /* uam_exec_request_call: requests waiting per processor */

/* --- exception observer --------------------------------------------------- */

/*
 * Called for every synchronous exception (a fault, a TRAP EXCEPTION, a fetch fault)
 * just before the ISA takes it, with precise state: earlier instructions retired,
 * cpu->pc at the faulting instruction (at its parent_pc if it continues another, as
 * in a delay slot). Returning UAM_HOOK_STOP makes uam_exec_run return
 * UAM_STOP_EXC_HOOK without delivering the exception; resuming re-executes the
 * instruction. Interrupts and resets are not reported.
 */
typedef uam_hook_action (*uam_exc_hook_fn)(void *ctx, uam_cpu *cpu, const uam_exception *e);
/*
 * With several exception observers, every one is called, in the order they were added,
 * each seeing the state the earlier ones left (cpu->pc is set once, before the first).
 * If any returns UAM_HOOK_STOP the run stops as above, after the rest have been called:
 * the exception is not delivered, and resuming re-executes the instruction, so every
 * observer sees it again. One observer behaves exactly as described above.
 */

/* --- interrupt observer --------------------------------------------------- */

typedef struct uam_interrupt {
    uint64_t from_pc;     /* where the hart was interrupted (it resumes there) */
    uint64_t handler_pc;  /* where the ISA entered the handler */
    uint64_t lines;       /* the lines that caused it (isa->irq_lines; 0 if unknown) */
} uam_interrupt;

/*
 * Called each time the ISA takes an interrupt, after it entered the handler (the
 * state is the handler's first instruction; interrupts are only taken between
 * blocks, so all earlier instructions have retired). Returning UAM_HOOK_STOP makes
 * uam_exec_run return UAM_STOP_IRQ_HOOK there; the interrupt has been taken.
 * Synchronous exceptions go to the exception observer instead.
 */
typedef uam_hook_action (*uam_irq_hook_fn)(void *ctx, uam_cpu *cpu, const uam_interrupt *irq);
/*
 * With several interrupt observers, every one is called, in the order they were added,
 * with the same uam_interrupt, each seeing the state the earlier ones left. If any returns
 * UAM_HOOK_STOP the run stops there (UAM_STOP_IRQ_HOOK) after the rest have been called.
 */

/* --- host integration ----------------------------------------------------- */

/*
 * Optional bridge to the host side (host I/O, real-time pacing). The executor
 * stays deterministic unless a host bridge makes it otherwise.
 */
typedef struct uam_exec_host {
    /* Called every `poll_interval` executed blocks (0 = 1024): deliver pending
     * host input to devices, optionally throttle to real time. */
    void (*poll)(void *ctx);
    /* The hart is idle and the next timer is `ticks` away (UINT64_MAX: none).
     * May block on host input. Sets *skip (<= ticks) to the virtual time to
     * advance. Returns false if nothing can ever wake the hart (deadlock). */
    bool (*idle)(void *ctx, uint64_t ticks, uint64_t *skip);
    void    *ctx;
    uint32_t poll_interval;
} uam_exec_host;

#define UAM_EXEC_DEFAULT_MAX_STALL (UINT64_C(1) << 22)

typedef struct uam_exec {
    uam_cpu         *cpu;
    uam_sched       *sched;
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
    volatile bool    stop_request;    /* set by uam_exec_stop, possibly from a signal handler */
    int64_t          stop_status;     /* status from uam_exec_stop / TRAP HALT */
    uam_exec_stats   stats;

    /* reset */
    bool             reset_request;
    uam_reset_kind   reset_kind;
    uam_reset_fn     reset_fn;
    void            *reset_ctx;

    /* PC hooks */
    uam_pc_hook     *hooks;
    uint32_t         n_hooks, cap_hooks;
    uint64_t         hook_filter[16];     /* 1024-bit pre-filter on hashed pcs */
    bool             hook_fired;          /* hooks already ran for (pc, icount) below */
    uint64_t         hook_fired_pc, hook_fired_icount;

    /* host bridge */
    uam_exec_host    host;
    uint32_t         blocks_since_poll;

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

    /* Bounds on virtual time, which (unlike icount) advances while the hart
     * waits. Both are deterministic: no host time is involved.
     *   max_time:  stop with UAM_STOP_TIME_LIMIT once uam_sched_now() reaches
     *              this absolute tick (0 = only at UAM_SCHED_TIME_MAX).
     *   max_stall: after this many consecutive stall rounds - an idle skip
     *              to the next timer, or a uam_sched_run_due that left timers
     *              due - without a single instruction retiring, the timers
     *              are taken to be unable to wake the hart (a WAIT whose
     *              interrupt line is not wired, say). A waiting hart then
     *              blocks on host input through host.idle(ticks = UINT64_MAX)
     *              instead of skipping time; if nothing could deliver input
     *              (no host bridge, or it reports a deadlock), and for a
     *              timer storm, the run stops with UAM_STOP_LIVELOCK.
     *              0 = never. Default UAM_EXEC_DEFAULT_MAX_STALL. */
    uint64_t         max_time;
    uint64_t         max_stall;
    uint64_t         stall, stall_icount;

    /* fault-loop detection */
    bool             last_fetch_fault_valid;
    uint64_t         last_fetch_fault_pc, last_fetch_fault_icount;

    /* uam_exec_request_fault_stop, uam_exec_request_stop_at_fault */
    bool             fault_stop;
    uint64_t        *fault_stop_pc;
    uam_stop_reason  fault_stop_why;
    /* uam_exec_request_call */
    uam_pc_hook      calls[UAM_EXEC_MAX_CALLS];   /* .pc unused */
    uint32_t         n_calls;

    /* uam_exec_set_history: a ring of the last hist_cap events (hist == NULL: off) */
    struct uam_hist_entry *hist;
    uint32_t         hist_cap, hist_n, hist_pos;

    /* Multiprocessor machines (uam_machine_add_cpus). Processor 0's executor
     * runs them all: `smp` lists every processor's executor, its own first,
     * and uam_exec_run(processor 0's) interleaves them in slices of `quantum`
     * instructions on the shared virtual clock (time advances while any
     * processor runs; idle skips happen only when every one waits). The
     * others point `ctl` at it: stop and reset requests, the host bridge,
     * the instruction budget and the time bounds are its; PC, exception and
     * interrupt observers and IR passes are per executor. Where the
     * interleaving stands (slice_*) is machine state: a run that stops
     * mid-slice resumes there, so splitting a run into several - or saving and
     * restoring a snapshot in between - interleaves exactly as one run would. */
    struct uam_exec **smp;
    uint32_t         n_smp, quantum;
    struct uam_exec *ctl;
    uam_cpu         *running;        /* the processor in its slice (NULL: single) */
    uint64_t         retired;        /* instructions all processors retired */
    uint32_t         slice_cpu;      /* the processor whose slice is current */
    uint64_t         slice_left;     /* instructions left in it (0: a fresh slice) */
    bool             round_ran;      /* a processor has run in the current round */
    uint64_t         slice_base;     /* the running processor's icount when slice_left was set */
    bool             smp_resync;     /* a snapshot was restored mid-slice: resume from slice_*;
                                      * or processors were added during a run of one */
    bool             in_run;         /* inside uam_exec_run (the controller's, for the others) */

} uam_exec;

uam_status      uam_exec_init(uam_exec *x, uam_cpu *cpu, uam_sched *sched);
void            uam_exec_fini(uam_exec *x);
/* Run until something stops the hart. max_insns = 0 means no limit. */
uam_stop_reason uam_exec_run(uam_exec *x, uint64_t max_insns);
/* Request a stop. Safe to call from a device, a hook, or a signal handler. From
 * a device or a hook the hart stops at the next instruction boundary. So it does
 * for a signal handler under the interpreter; native code learns of a request made
 * behind its back when it next comes back to the run loop, at a block boundary at
 * most a few thousand blocks on. */
void            uam_exec_stop(uam_exec *x, int64_t status);
/*
 * For a data access the bus refused on purpose (a guard, guard.h), made while x's
 * processor runs: stop the run with UAM_STOP_GUARD instead of delivering the
 * exception the access raises. cpu->pc is then the faulting instruction (as for an
 * exception observer's stop: resuming re-executes it), also stored in *pc_out if
 * pc_out is not NULL. If the block ends without an exception (the access's failure
 * was absorbed, or it came from a device between instructions), the run stops at
 * the next instruction boundary instead. A request made outside uam_exec_run is
 * dropped when the next run starts.
 */
void            uam_exec_request_fault_stop(uam_exec *x, uint64_t *pc_out);
/* The same with another stop reason (UAM_STOP_UNMAPPED: the --unknown-mmio stop policy). */
void            uam_exec_request_stop_at_fault(uam_exec *x, uint64_t *pc_out, uam_stop_reason why);
/*
 * Call fn, as a PC hook is called, at the next instruction boundary of x's processor:
 * made while that processor runs (from a bus watch, a device), the instruction executing
 * now completes first, and fn then sees precise state with pc the next instruction to
 * run. fn returning UAM_HOOK_STOP makes uam_exec_run return UAM_STOP_HOOK there. A request
 * for an fn and ctx already waiting changes nothing; up to UAM_EXEC_MAX_CALLS different
 * ones wait per processor and are called in the order they were made (a further one
 * replaces the last). If the instruction raises an exception, fn is called once the
 * handler is entered; if the run ends first (a stop at that instruction), fn is called
 * before uam_exec_run returns, so no request outlives its run. A request made outside
 * uam_exec_run is dropped when the next run starts; uam_exec_cancel_call withdraws one.
 * For acting on a data access once it has happened (rules.h).
 */
void            uam_exec_request_call(uam_exec *x, uam_pc_hook_fn fn, void *ctx);
void            uam_exec_cancel_call(uam_exec *x, uam_pc_hook_fn fn, void *ctx);

/* Request a reset at the next instruction boundary. uam_exec_run performs it
 * through the reset handler and keeps running; without a handler it returns
 * UAM_STOP_RESET. */
void            uam_exec_request_reset(uam_exec *x, uam_reset_kind kind);
void            uam_exec_set_reset_handler(uam_exec *x, uam_reset_fn fn, void *ctx);

/* PC hooks. Several hooks may share a pc; they run in insertion order.
 * Adding or removing a hook discards translated code. */
uam_status      uam_exec_add_pc_hook(uam_exec *x, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool            uam_exec_remove_pc_hook(uam_exec *x, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool            uam_exec_has_pc_hook(const uam_exec *x, uint64_t pc);

void            uam_exec_set_host(uam_exec *x, const uam_exec_host *host);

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
typedef enum uam_hist_kind { UAM_HIST_BLOCK, UAM_HIST_EXC, UAM_HIST_IRQ } uam_hist_kind;
typedef struct uam_hist_entry {
    uam_hist_kind kind;
    uam_exc_kind  exc;      /* UAM_HIST_EXC */
    uint64_t      pc;       /* BLOCK: its first pc; EXC: the faulting instruction; IRQ: the handler */
    uint64_t      icount;   /* the processor's when it happened */
    uint64_t      a, b;     /* EXC: cause, tval; IRQ: the pc it came from, the pending lines */
} uam_hist_entry;
uam_status      uam_exec_set_history(uam_exec *x, uint32_t n);
void            uam_exec_history_clear(uam_exec *x);
/* Copy up to max entries, oldest first, into out; returns how many. */
size_t          uam_exec_history(const uam_exec *x, uam_hist_entry *out, size_t max);
/* Print the history: a heading, then one line per event, each starting with prefix. */
void            uam_exec_history_print(const uam_exec *x, FILE *out, const char *prefix);

/*
 * Bring x, the executor of a processor added to a machine, in line with `from`, the
 * controlling executor: the settings processor 0's executor keeps the others' in line
 * with (block size, verification, optimization, chaining, traces, the JIT), the history
 * length, every pc hook and pass, and the instruments from owns, made anew for x in
 * from's pass order: coverage of the same shape counting into `cov` (NULL: none), compare
 * logging into from's state (attached as from's is), call tracking into `frames` (NULL:
 * none), and the exception, interrupt and processor observers. uam_machine_add_cpus calls
 * it for every processor it adds.
 */
uam_status      uam_exec_inherit(uam_exec *x, const uam_exec *from, uam_cov_state *cov,
                                 uam_frame_state *frames);

/* Discard every translation of x's processor: blocks are translated again, through the
 * current hooks and passes, when next reached. Safe at any time, also from something the
 * running block called (a device, a helper, a watch): the rest of that block runs as it was
 * translated, and its memory is freed once the run loop is between blocks (at once when x
 * is not running). */
void            uam_exec_flush(uam_exec *x);

/* Enable the native JIT backend. Returns false (and stays on the interpreter) if code
 * generation is unavailable on this host. Call after uam_exec_init, before running. */
bool            uam_exec_enable_jit(uam_exec *x);

#endif /* UAM_EXEC_H */
