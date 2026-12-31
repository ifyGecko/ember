/*
 * uam/hart.h - A hart (a hardware thread: a processor), as boards and tools see it.
 *
 * A machine's harts are bricks (uam_machine_hart), each under the name it was placed with
 * (uam_machine_add_hart; uam_machine_add_harts names them "hart0", "hart1", ...). A board
 * asks a hart for its registers by name and its pc, hands it to its ISA module's setters
 * (uam/isa/<isa>.h: they take the uam_hart *), and wires interrupt lines to it
 * (uam_cpu_irq_sink with the hart as its context). Tools set how a hart runs (the JIT,
 * traces) and hook its execution.
 *
 * This header also holds the vocabulary of running a machine: why a run stopped, PC
 * hooks and the exception and interrupt observers (whose callbacks receive the
 * processor as the ISA module's uam_cpu, cpu.h), traces, statistics and the history.
 *
 * Dependencies: brick.h, isa.h.
 */
#ifndef UAM_HART_H
#define UAM_HART_H

#include <stdio.h>

#include "uam/brick.h"
#include "uam/instrument.h"
#include "uam/isa.h"

/* ---- why a run stopped -------------------------------------------------------------- */

typedef enum uam_stop_reason {
    UAM_STOP_NONE,
    UAM_STOP_REQUEST,     /* uam_machine_stop() (e.g. test finisher device) */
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
    UAM_STOP_GUARD,       /* a guarded access (guard.h) */
    UAM_STOP_UNMAPPED,    /* an access nothing decodes (the unknown-MMIO stop policy) */
} uam_stop_reason;

/* The livelock bound a machine starts with (uam_machine_set_max_stall): rounds in which
 * timers fire and no instruction retires before a run stops with UAM_STOP_LIVELOCK. */
#define UAM_DEFAULT_MAX_STALL (UINT64_C(1) << 22)

const char *uam_stop_reason_str(uam_stop_reason r);
/* "load-fault", "trap", ...: the name the traces and the replay verdicts give a kind. */
const char *uam_exc_kind_str(uam_exc_kind k);

/* ---- hooks and observers ------------------------------------------------------------ */

typedef enum uam_hook_action {
    UAM_HOOK_CONTINUE,  /* run on (from cpu->pc, which the hook may have changed) */
    UAM_HOOK_STOP,      /* the run returns UAM_STOP_HOOK */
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

/*
 * Called for every synchronous exception (a fault, a TRAP EXCEPTION, a fetch fault)
 * just before the ISA takes it, with precise state: earlier instructions retired,
 * cpu->pc at the faulting instruction (at its parent_pc if it continues another, as
 * in a delay slot). Returning UAM_HOOK_STOP makes the run return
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

typedef struct uam_interrupt {
    uint64_t from_pc;     /* where the hart was interrupted (it resumes there) */
    uint64_t handler_pc;  /* where the ISA entered the handler */
    uint64_t lines;       /* the lines that caused it (isa->irq_lines; 0 if unknown) */
} uam_interrupt;

/*
 * Called each time the ISA takes an interrupt, after it entered the handler (the
 * state is the handler's first instruction; interrupts are only taken between
 * blocks, so all earlier instructions have retired). Returning UAM_HOOK_STOP makes
 * the run return UAM_STOP_IRQ_HOOK there; the interrupt has been taken.
 * Synchronous exceptions go to the exception observer instead.
 */
typedef uam_hook_action (*uam_irq_hook_fn)(void *ctx, uam_cpu *cpu, const uam_interrupt *irq);
/*
 * With several interrupt observers, every one is called, in the order they were added,
 * with the same uam_interrupt, each seeing the state the earlier ones left. If any returns
 * UAM_HOOK_STOP the run stops there (UAM_STOP_IRQ_HOOK) after the rest have been called.
 */

/* ---- traces, statistics, history ---------------------------------------------------- */

enum uam_trace_flag {
    UAM_TRACE_BLOCKS = 1u << 0,  /* each executed block's pc (uam_trace_set_range) */
    UAM_TRACE_IR     = 1u << 1,  /* IR of each translated block */
    UAM_TRACE_EXC    = 1u << 2,  /* exceptions, interrupts and resets */
    UAM_TRACE_CALL   = 1u << 4,  /* the call instructions reached, and who answered (calls.h) */
    /* 1u << 3: free. TODO: a trace that detects device polling loops of any shape (see
     * the TODO at the end of src/exec/spin.c). */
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
    uint64_t jit_epochs;         /* times the JIT's link epoch moved (by cause: below) */
    uint64_t blocks_dropped;     /* stale blocks dropped at lookup (uam_tcache.dropped) */
    uint64_t dtlb_flushes;       /* data-TLB flushes, whole or one set (uam_cpu.dtlb_flushes) */
    uint64_t xlate_changes;      /* uam_cpu_xlate_changed calls (uam_cpu.xlate_gen) */
    /* Changes of translation in detail (REDESIGN 18.5): what an address-space switch, a
     * page invalidation and a link epoch cost. Counted always, each on a path that is
     * already slow (never on a path native code or the interpreter's loop takes per
     * instruction, nor on a lookup that finds its block); uam-run prints them with --stats
     * only. Those kept by the processor (uam_cpu, cpu.h) and by the translation cache
     * (uam_tcache) are summed by uam_machine_get_stats, as the four above are. */
    uint64_t xlate_switches;     /* address-space switches: x86 CR3 loads, classic PowerPC
                                  * segment register writes, MIPS ASID changes */
    uint64_t xlate_full;         /* full changes (uam_cpu_xlate_changed), a flushed hart's
                                  * switches included */
    uint64_t xlate_page_calls;   /* page changes (uam_cpu_xlate_changed_page) */
    uint64_t xlate_page_code;    /* of those, the ones that moved xlate_gen */
    uint64_t xlate_page_unbounded; /* of those, the ones that moved it only because a block
                                    * that is not remappable was cached */
    uint64_t isa_walks;          /* ISA translations from guest tables after its own cache
                                  * missed (x86 page walks; classic PowerPC BAT and hashed
                                  * table lookups) */
    uint64_t dtlb_page_drops;    /* data-TLB entries dropped by page changes */
    uint64_t dtlb_kept;          /* data-TLB entries kept across a switch (harts whose
                                  * caches are kept, uam_hart_set_caches; cpu.h) */
    uint64_t remaps_held;        /* mapped blocks whose pages, translated again after
                                  * xlate_gen moved, are still where they were fetched from */
    uint64_t remaps_failed;      /* lookups whose revalidation kept no block (those found
                                  * elsewhere stay), and blocks not remappable, dropped */
    uint64_t blocks_dropped_key; /* blocks dropped: their pc looked up under another
                                  * privilege level or code key (none: a pc keeps both) */
    uint64_t blocks_dropped_code;/* blocks dropped: a code page of theirs was written */
    uint64_t blocks_replaced;    /* blocks freed at an insert, their pc holding its most */
    uint64_t tcache_flushes;     /* translation cache emptied (every block discarded) */
    uint64_t tcache_full_flushes;/* of those, because it held its most blocks */
    uint64_t tcache_max_blocks;  /* the most blocks one hart's cache held at once (the
                                  * largest over the harts) */
    uint64_t jit_epochs_xlate;   /* link epochs that moved because xlate_gen did */
    uint64_t jit_epochs_tc;      /* ... else because the translation cache's generation did
                                  * (a block dropped, replaced or flushed, code written) */
    uint64_t jit_epochs_key;     /* ... else because the privilege level or code key changed
                                  * (the first epoch of a JIT counts under none of the three) */
    uint64_t jit_unlinks;        /* direct links unpatched when an epoch moved (a change of
                                  * key alone unpatches none) */
    uint64_t jit_links;          /* direct links made (a constant EXIT patched) */
    uint64_t jit_slot_links;     /* jump-table and computed-exit entries made */
    uint64_t jit_dtlb_handoffs;  /* data-TLB sets emptied to serve another privilege class */
    uint64_t jit_arena_flushes;  /* the JIT's code arena filled: every compiled block dropped */
} uam_exec_stats;

/*
 * Execution history, for "how did it get here": a ring of the processor's last n events
 * (blocks it entered, exceptions it took, interrupt handlers it entered), off by default:
 * the observing instrument uam_history_create keeps one on a hart or on every hart.
 */
typedef enum uam_hist_kind { UAM_HIST_BLOCK, UAM_HIST_EXC, UAM_HIST_IRQ } uam_hist_kind;
typedef struct uam_hist_entry {
    uam_hist_kind kind;
    uam_exc_kind  exc;      /* UAM_HIST_EXC */
    uint64_t      pc;       /* BLOCK: its first pc; EXC: the faulting instruction; IRQ: the handler */
    uint64_t      icount;   /* the processor's when it happened */
    uint64_t      a, b;     /* EXC: cause, tval; IRQ: the pc it came from, the pending lines */
} uam_hist_entry;

/* ---- the hart --------------------------------------------------------------------- */

/* Its brick (its name: the one it was placed with). */
uam_brick     *uam_hart_brick(uam_hart *h);
/* Its index in its machine (uam_machine_hart): the order it was placed in. Traces and
 * tools name the hart by its brick's name. */
unsigned       uam_hart_index(const uam_hart *h);
const uam_isa *uam_hart_isa(const uam_hart *h);
/* The id its guest reads as its own (mhartid, MPIDR's Aff0, EBase.CPUNum, PIR; on x86 id 0
 * is the bootstrap processor): its index unless the board sets another, before sealing
 * (after it the call is refused with an error line and changes nothing). Harts of two ISAs
 * in one machine number their cores apart: each may read 0. */
void           uam_hart_set_arch_id(uam_hart *h, uint64_t id);
uint64_t       uam_hart_arch_id(const uam_hart *h);
/* The hart's byte order (isa.h, uam_byte_order). For an ISA whose order is chosen or
 * switchable, the board sets it before sealing: big-endian or little (the default); of a
 * switchable ISA it is the order the hart resets to, which its guest may change as it
 * runs. UAM_ERR_INVALID (logged) for the order an ISA of a fixed order does not have (its
 * own is accepted and changes nothing); UAM_ERR_SEALED after sealing. */
uam_status     uam_hart_set_big_endian(uam_hart *h, bool big);
/* The hart's order: its ISA's fixed one, else the one its board set (a switchable ISA's
 * reset order, whatever its guest has switched to since). */
bool           uam_hart_big_endian(const uam_hart *h);
/* How the hart's memory caches meet a change of address space (REDESIGN 5.2, 18.2):
 *   UAM_CACHES_FLUSHED  a switch empties the data TLB and the ISA's walk cache (default)
 *   UAM_CACHES_KEPT     a switch drops only what its ISA cannot prove unchanged
 * A kept hart is the processor's TLB as its architecture describes it: a guest that
 * edits a mapping and relies on a switch, not the architecture's invalidation, to see
 * the edit may see the old mapping, as on the processor; a flushed hart shows the new.
 * Before sealing; UAM_ERR_SEALED after it. Sealing refuses KEPT on a hart whose ISA cannot
 * keep (isa.h, keeps_scopes), naming the hart and its ISA. Not in a snapshot: parameters
 * are not compared (4.9) and caches are not state. */
typedef enum uam_hart_caches { UAM_CACHES_FLUSHED, UAM_CACHES_KEPT } uam_hart_caches;
uam_status      uam_hart_set_caches(uam_hart *h, uam_hart_caches c);
uam_hart_caches uam_hart_caches_of(const uam_hart *h);
/* Where a reset starts the hart: the machine's reset pc (uam_machine_set_reset_pc, or the
 * entry passed to uam_machine_reset) unless the board gives the hart its own, which every
 * later reset of the hart uses instead. Takes effect at the next reset (sealing's is the
 * first). */
void           uam_hart_set_reset_pc(uam_hart *h, uint64_t pc);
uint64_t       uam_hart_reset_pc(const uam_hart *h);

/* The pc: the next instruction to run. Setting it from outside the guest (a hook that
 * emulates code, a debugger) is uam_cpu_set_pc's: the ISA drops state it carried across
 * a block boundary for the old pc's instruction group. */
uint64_t       uam_hart_pc(const uam_hart *h);
void           uam_hart_set_pc(uam_hart *h, uint64_t pc);
/* Instructions the hart has issued. */
uint64_t       uam_hart_icount(const uam_hart *h);
/* The clock the hart counts on: its machine's (one instruction clock follows whichever
 * hart runs) unless the board set another. Its ISA module reads time and arms its own
 * timers there. */
uam_clock     *uam_hart_clock(const uam_hart *h);
/* The clock the hart counts on, a clock of its machine: the root, a node or a cycle clock
 * (clock.h). On a cycle clock the hart keeps time of its own, in that clock's cycles, which
 * every instruction advances by its cost; on any other its time is the instruction clock's.
 * Before sealing (UAM_ERR_SEALED after it); sealing refuses a clock of another machine,
 * naming both. */
uam_status     uam_hart_set_clock(uam_hart *h, uam_clock *c);
/* On a cycle clock: charge one cycle per instruction whatever the CPU model's costs (the
 * honest choice for a core whose documented timings are a fiction); an ISA without costs
 * charges one cycle per instruction anyway. Before sealing (UAM_ERR_SEALED after it). */
uam_status     uam_hart_set_unit_cost(uam_hart *h, bool unit);
/* Bus timing (REDESIGN 23.2, 23.3): the hart makes each access its lifter schedules at
 * the cycle inside the instruction the schedule gives it (its offset), not at the
 * instruction's end; a device reads that time (uam_device_now). Off by default, and a
 * hart without it runs as before, its blocks and their code unchanged. Decided when its
 * blocks are translated. Before sealing (UAM_ERR_SEALED after it). Sealing refuses it,
 * naming the hart: on an ISA without schedules (isa.h, bus_timing), on the instruction
 * clock (no cycle clock), on unit cost (uam_hart_set_unit_cost), and on a machine of
 * several harts. Not in a snapshot (a parameter, as the clock and unit cost are). On a
 * bus-timed hart a device access (not RAM or ROM) first fires the timers due by its time,
 * in the scheduler's order, so a timer that expires inside an instruction is seen by a
 * later access of it; and a model may sample its interrupt lines before an instruction's
 * end (isa.h, irq_sample), a line raised after that point taken one instruction later. An
 * interrupt change held so is saved in a snapshot (the record "bus/HART", only while
 * there is one). REDESIGN 23.4. */
uam_status     uam_hart_set_bus_timing(uam_hart *h, bool on);
bool           uam_hart_bus_timing(const uam_hart *h);
/* A steal (REDESIGN 23.4): `cycles` of the hart's clock taken from it from root tick `when`
 * on, by a device that holds the bus (a DMA, a fetch that halts the processor). A bus-timed
 * hart takes it at its first cycle at or after `when` of a kind its model halts on (isa.h,
 * steal_halts), within an instruction or at its end if no such cycle follows: every later
 * access of the instruction, and its end, move by `cycles`. A hart without bus timing
 * takes it at its first instruction boundary at or after `when`: its next instruction
 * starts that much later. A hart that waits takes it when it wakes, as much of it as is
 * left (none, once `when` + `cycles` has passed); an interrupt wakes it before its entry, so
 * one due in the entry's cycles is taken whole, as on a hart that ran. In either case the timers due in the
 * cycles taken fire before the interrupts of that boundary are taken, and the time limit
 * holds with it: a steal armed before an instruction is foreseen by the limit's rule, one
 * taken at a boundary that would end past the limit stops the run before it, and one an
 * access of the instruction arms (or a timer fired at it) is the declared most of the
 * devices (uam_device_max_stall, device.h). Several steals taken at one cycle follow
 * each other. Up to UAM_HART_STEALS at once (UAM_ERR_INVALID past that: none taken). A
 * steal from a timer's callback names the time the timer was due: on a bus-timed hart a
 * callback runs at the device access after it, whose time uam_device_now gives. The
 * instruction clock counts instructions and ignores it (UAM_OK, nothing taken); a world
 * not sealed refuses it (UAM_ERR_SEALED). A steal not yet taken is state of the hart (the
 * snapshot record "bus/HART"). */
#define UAM_HART_STEALS 8u
uam_status     uam_hart_steal(uam_hart *h, uint64_t when, uint64_t cycles);
/* The cycles of the steals armed on the hart and not yet taken. */
uint64_t       uam_hart_steal_pending(const uam_hart *h);
/* The hart's time: its cycle clock's count (cycles since sealing, with the ones it skipped
 * while waiting); 0 on any other clock. uam_hart_idle_cycles: of them, those skipped while
 * it waited (an idle skip to a timer, a catch-up with the timeline). */
uint64_t       uam_hart_cycles(const uam_hart *h);
uint64_t       uam_hart_idle_cycles(const uam_hart *h);
/* The cycles the devices the hart accessed stalled it by (uam_device_stall), ever: a
 * diagnostic, not state (a restore leaves it). Taken before and after an access, the
 * difference is that access's stall, so its time is the hart's cycles less it (the
 * runner's --trace mmio on a bus-timed hart). */
uint64_t       uam_hart_stalled_cycles(const uam_hart *h);
/* The address space the hart executes in: its fetches, loads and stores go there. The
 * machine's first (uam_machine_space) unless the board sets another of the machine's
 * before sealing (UAM_ERR_SEALED after it; the space is of the hart's machine, which
 * sealing checks, a refusal naming both). Fixed from sealing on. */
uam_status     uam_hart_set_space(uam_hart *h, uam_space *s);
uam_space     *uam_hart_space(const uam_hart *h);
/* The hart's register space `which` ("msr" on x86; "spr" and "dcr" on PowerPC; "eri" on
 * Xtensa: the names its ISA module declares, isa.h), an address space of its own that no
 * hart executes in. Placed in the machine when first asked for, before sealing, named
 * "<hart>.<which>" ("hart0.msr"); later calls return the same space, and after sealing
 * one that was not asked for is refused. NULL, with the reason logged: the ISA has no
 * such space, or it cannot be placed. Register n is at n times the register width (an
 * MSR at 8 * its index; a PowerPC SPR or DCR at 4 * its number; an Xtensa external
 * register at its own address). It holds device regions only (uam_space_map_device and
 * uam_space_set_unmapped; RAM, ROM and aliases are refused) and adds nothing to a
 * snapshot's memory. The ISA module reads and writes it for the instructions that reach
 * those registers, the hart as master; what nothing maps there is the module's own
 * policy, as before the space existed (uam/isa/<isa>.h says which). */
uam_space     *uam_hart_reg_space(uam_hart *h, const char *which);
/* The hart waits for an interrupt (WFI, HLT, ...; an x86 application processor before
 * its startup IPI). */
bool           uam_hart_waiting(const uam_hart *h);
/* A register by the name the ISA's debugger view gives it ("a0", "r3", "eax", "pc": see
 * uam_isa_reg_by_name), up to 64 bits wide. UAM_ERR_INVALID: the ISA has no such
 * register, or it is wider. */
uam_status     uam_hart_reg_read(uam_hart *h, const char *name, uint64_t *val);
uam_status     uam_hart_reg_write(uam_hart *h, const char *name, uint64_t val);

/* PC hooks on this hart alone (uam_machine_add_pc_hook: on every hart). Several hooks
 * may share a pc; they run in insertion order. Adding or removing one discards
 * translated code. */
uam_status     uam_hart_add_pc_hook(uam_hart *h, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool           uam_hart_remove_pc_hook(uam_hart *h, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
/*
 * A board's own altering hook: the pc hooks that replace guest behaviour (a firmware
 * function emulated, registers set at an entry point) as the instrument `name`
 * (instrument.h, type "hook", UAM_BRICK_ALTERING) on a hart, or on every hart for NULL
 * (uam_machine_add_pc_hook's). A snapshot taken with it names it, so it loads only into a
 * machine built with a hook of that name, and the reverse. uam_hook_add puts a pc of it
 * in (UAM_ERR_INVALID: not a hook, or no fn); uam_instrument_remove takes every pc off.
 * A hook that only watches (a probe, a log line) stays a plain pc hook.
 */
uam_instrument *uam_hook_create(uam_machine *m, const char *name, uam_brick *target);
uam_status     uam_hook_add(uam_instrument *hook, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
/* The other places on this hart alone, beside their machine-wide forms (machine.h, on every
 * hart): exception and interrupt observers and cpu observers (cpu.h), subscriber lists
 * (common.h) called in the order added, whose add returns an id (>= 0; -1 when out of
 * memory or given NULL) that remove takes; and IR passes (pass.h: the struct is referenced,
 * not copied; adding the same pass twice is UAM_ERR_INVALID; adding or removing one
 * discards translated code). An id from a machine-wide add stands for its subscription
 * on every hart: remove it with the machine-wide call, not hart by hart. */
struct uam_pass;
int            uam_hart_add_exc_hook(uam_hart *h, uam_exc_hook_fn fn, void *ctx);
void           uam_hart_remove_exc_hook(uam_hart *h, int id);
int            uam_hart_add_irq_hook(uam_hart *h, uam_irq_hook_fn fn, void *ctx);
void           uam_hart_remove_irq_hook(uam_hart *h, int id);
int            uam_hart_add_cpu_observer(uam_hart *h, const uam_cpu_observer *obs);
void           uam_hart_remove_cpu_observer(uam_hart *h, int id);
uam_status     uam_hart_add_pass(uam_hart *h, const struct uam_pass *p);
bool           uam_hart_remove_pass(uam_hart *h, const struct uam_pass *p);

/*
 * How the hart runs: its own settings, which nothing copies from another hart (the
 * uam_machine_set_ calls of these names set every hart).
 *   jit:          compile blocks to native code (default off: the interpreter); returns
 *                 whether the JIT is on, false where code generation is unavailable on
 *                 this host. Before running.
 *   chain:        native code jumps straight from block to block (default on)
 *   optimize:     the IR optimizer on every new block (default on)
 *   verify:       the IR verifier on every new block (default on)
 *   max_block:    the most guest instructions in one block (0 keeps the default)
 */
bool           uam_hart_set_jit(uam_hart *h, bool on);
void           uam_hart_set_chain(uam_hart *h, bool on);
void           uam_hart_set_optimize(uam_hart *h, bool on);
void           uam_hart_set_verify(uam_hart *h, bool on);
void           uam_hart_set_max_block(uam_hart *h, uint32_t n);
/*
 * Traces (enum uam_trace_flag), written to the trace output (stderr by default): the blocks
 * the hart runs (only pcs in [lo, hi), hi = 0: all, and only once its icount reaches
 * `after`), the IR of each block it translates, its exceptions, interrupts and resets.
 * Flags that change what is translated (BLOCKS, IR) apply to blocks translated from then
 * on (uam_hart_flush for the rest). A trace is the instrument `name` (instrument.h, type
 * "trace", observing) on a hart, or on every hart for NULL; one per hart (a second is
 * refused naming the hart), and uam_instrument_remove turns its harts' traces off.
 * uam_hart_trace reads a hart's flags (0: none). The trace output is the hart's own,
 * where its other diagnostics go as well.
 */
uam_instrument *uam_trace_create(uam_machine *m, const char *name, uam_brick *target,
                                 unsigned flags);
void           uam_trace_set_flags(uam_instrument *trace, unsigned flags);
unsigned       uam_trace_flags(const uam_instrument *trace);
void           uam_trace_set_range(uam_instrument *trace, uint64_t lo, uint64_t hi,
                                   uint64_t after);
unsigned       uam_hart_trace(const uam_hart *h);
void           uam_hart_set_trace_out(uam_hart *h, FILE *out);
FILE          *uam_hart_trace_out(const uam_hart *h);
/* The hart's own statistics (uam_machine_get_stats: every hart's, added up). */
void           uam_hart_get_stats(const uam_hart *h, uam_exec_stats *out);
/* Copy up to max history entries, oldest first, into out; returns how many. Print them:
 * a heading, then one line per event, each starting with prefix. */
size_t         uam_hart_history(const uam_hart *h, uam_hist_entry *out, size_t max);
void           uam_hart_history_print(const uam_hart *h, FILE *out, const char *prefix);
bool           uam_hart_history_on(const uam_hart *h);   /* a history ring is kept */
/*
 * The history as the instrument `name` (type "history", observing) on `target`: a hart, or
 * NULL for every hart of m, each keeping its last n events (n >= 1). While a hart keeps
 * one its native code is not chained, so that every block is seen. Placed at any time; a
 * hart keeps one history, so a second instrument on it is refused. NULL with an error
 * line: n of 0, a target that is not a hart of m, a hart that keeps one already, a name
 * taken, out of memory. Removing it drops the rings. uam_history_clear empties the rings
 * of the harts it covers (nothing for an instrument that is not a history).
 */
uam_instrument *uam_history_create(uam_machine *m, const char *name, uam_brick *target,
                                   uint32_t n);
void           uam_history_clear(uam_instrument *i);
/* Drop the code translated for the hart: it is translated again as it runs (after a
 * change of what is translated, such as trace flags). */
void           uam_hart_flush(uam_hart *h);
/* The pc hooks at the hart's current pc and icount count as run: when it starts there,
 * they do not run again (a run that resumes where a hook stopped it). */
void           uam_hart_skip_hooks_here(uam_hart *h);
/* The coverage pass the hart runs (cov.h; NULL: none). */
struct uam_cov_pass *uam_hart_cov_pass(uam_hart *h);

#endif /* UAM_HART_H */
