/*
 * jit.h - Optional native-code backend for UAM-IR (internal to the core).
 *
 * The JIT compiles a verified, optimized block into host machine code that produces
 * exactly the result uam_interp_block would (docs/uam-isa.md section 9), and the run
 * loop runs that code instead of interpreting. It is a second backend, never the
 * contract: the interpreter remains the reference, blocks it cannot compile run
 * interpreted, and a host without a code generator disables it transparently.
 *
 * Design (jit_impl.h: jit.c is the host-independent core, jit_x86.c and jit_a64.c the
 * code generators): one compiled function per block, emitting inline host code
 * for the hot opcodes (IMARK, GET, PUT, LD, plain ST, EXIT, COV and the common integer,
 * compare, select and conversion ops) and calling shared C for the rest - rare pure
 * ops go through the same evaluator as the interpreter (ir_eval.h), and memory accesses
 * off the inline data-TLB path, AMO/CAS, SYSRD/SYSWR and HELPER go through execops.h
 * and the ISA's own functions, so the two backends cannot diverge. Every op compiles;
 * a block too large for the code buffer is marked to run on the interpreter.
 *
 * Profiling: UAM_PERF_MAP and UAM_JIT_OPMAP make the JIT describe the code it places
 * (docs/jit-perf.md).
 *
 * The compiled code is attached to the block (uam_block.backend) and freed with it.
 *
 * Chaining. A block that ends with EXIT (to a constant pc, or to a computed one) may
 * jump straight into the compiled code of the next block instead of returning to the
 * run loop. Each EXIT owns a link slot (target pc, entry, epoch) stored with the code.
 * A slot starts empty; when an EXIT misses, uam_jit_run notes the slot, and if the
 * next block the run loop executes natively is the one that EXIT went to, the slot is
 * pointed at it. An EXIT to a constant pc ends in a direct jump, and linking it patches
 * that jump to the next block's body; unlinked, it leads to the miss path. Every jump
 * so patched is on a list, and all are unlinked whenever the epoch moves (below; on a
 * hart whose caches are kept, those between blocks a change of translation left where
 * they were stay), so native code never takes one from another epoch. A computed EXIT's slot caches its
 * first target of the epoch (compared
 * at run time); its other targets go through a jump table shared by all blocks, a
 * direct-mapped cache of (target pc, entry, epoch) indexed by a hash of the pc and
 * linked the same way, so an EXIT with many targets (a switch, a return) chains too.
 *
 * The jump is taken only when returning to the run loop would change nothing: no exit
 * request (stop, reset, interrupt line change, code write, translation change - the
 * same condition an IMARK checks), the deadline not reached (no timer due, no budget
 * exhausted), chain budget left (host polling; on a cycle clock under the instruction
 * bound by whole blocks, refilled by jit_br_refill), and the link current: a slot's epoch
 * compared, or a constant EXIT's jump still linked. The
 * epoch moves on whenever a linked block may have become invalid: a block freed or
 * gone stale (uam_tcache.gen) or a translation change (cpu->xlate_gen). Within one
 * epoch each privilege level and code key (cpu->priv, cpu->code_key) has a value of
 * its own, which the slots compare: a change of key switches the value and keeps every
 * link (a link joins two blocks of one key; jit.c, uam_jit_run). Bridges stop the
 * chain if the privilege level, the bus mapping (direct_gen) or the next timer changed
 * during the block. Interrupts are only taken by the run loop, so
 * this relies on everything that can make isa->irq_take() newly succeed (a line
 * change, an interrupt-enable or software-interrupt write) requesting an exit, as an
 * IMARK would need anyway (isa.h).
 *
 * Stopping. Native code keeps icount in a register, relative to where it must stop
 * (cpu->icount_stop: the deadline, or 0 after an exit request), so an IMARK counts and
 * tests in one add and a branch on its sign. It reads icount_stop on entry and after
 * every call it makes into C, which is where a block's own doing can change it: a
 * request made there stops the block at the next IMARK, as on the interpreter. One made
 * from outside the run (a signal handler: uam_machine_stop) is seen when native code next
 * comes back to the run loop, which the chain budget bounds. On a hart on a cycle clock
 * the register holds its cycles instead, relative to the same stop, at the start of the
 * instruction being run; each IMARK adds the cost of the one before it (REDESIGN 19.7,
 * uam_jit_run_cycles).
 */
#ifndef UAM_JIT_H
#define UAM_JIT_H

#include "uam/exec.h"
#include "uam/ir.h"

typedef struct uam_jit uam_jit;

/* backend sentinel: this block must run on the interpreter. */
#define UAM_JIT_INTERP ((void *)1)

/* Create a JIT for `x` (its tcache is flushed when the code arena fills), or NULL if
 * native code generation is unavailable on this host. */
uam_jit *uam_jit_create(uam_exec *x);
void     uam_jit_destroy(uam_jit *j);
/* Where the helper bridge counts calls (uam_machine_count_helpers; NULL: nowhere). */
void     uam_jit_set_helper_calls(uam_jit *j, uint64_t *counts);

/* Compile `blk` (verified and optimized). Sets blk->backend to the entry point, or to
 * UAM_JIT_INTERP if the block must be interpreted. Returns false only on a hard error
 * (out of memory). */
bool     uam_jit_compile(uam_jit *j, uam_block *blk);

typedef struct uam_jit_chain {
    uint32_t budget;   /* in: blocks that may be entered by chaining (0 = none) */
    bool     link;     /* in: blk may become the target of earlier blocks' links (no
                        * PC hook on its first instruction) */
    uint32_t hops;     /* out: blocks entered by chaining; *res is the last one's */
} uam_jit_chain;

/* Run a block previously compiled (blk->backend is a real entry, not UAM_JIT_INTERP),
 * and possibly the blocks it chains into. */
void     uam_jit_run(uam_jit *j, const uam_block *blk, uint64_t *temps, uam_jit_chain *chain,
                     uam_block_result *res);
/* The same for a block compiled for a hart on a cycle clock (sched.h; uam_jit_compile
 * gives such a hart's blocks the cycle form): native code stops at the first instruction
 * that starts at or past the deadline in the hart's cycles (cpu->icount_deadline), and
 * leaves cpu->cycles, cpu->icount and the timeline where the interpreter's cycle form
 * would (REDESIGN 19.7). */
void     uam_jit_run_cycles(uam_jit *j, const uam_block *blk, uint64_t *temps,
                            uam_jit_chain *chain, uam_block_result *res);
/* Before uam_jit_run_cycles, for that run only: its chain runs under the instruction bound
 * by whole blocks (run.c, bound_by_blocks), up to `limit` instructions, and when its hop
 * budget runs out it may take up to `cap` more hops in all, as many at a time as blocks
 * of the hart's largest size still fit whole before the limit (jit.c, jit_br_refill). */
void     uam_jit_chain_refill(uam_jit *j, uint64_t limit, uint32_t cap);

/* The native F ops of REDESIGN 20.4 and 20.8 (x86-64 only): an F op that meets the rules
 * there is a host instruction, checked at run time and redone by the core where a check
 * fails (the cold path). What this JIT may emit: UAM_JIT_FN_ON, the native path at all
 * (off on other hosts and with UAM_JIT_FNATIVE=0 in the environment); UAM_JIT_FN_FMA, FMA
 * too (a host fused multiply-add, not under UAM_JIT_BASELINE). For tests: after
 * uam_jit_fp_count(j), the blocks it compiles count the F ops their code sends to the cold
 * path, which uam_jit_fp_cold reads (without it, the cold path counts nothing). */
#define UAM_JIT_FN_ON    1u
#define UAM_JIT_FN_FMA   2u
#define UAM_JIT_FN_COUNT 4u
unsigned uam_jit_fnative(const uam_jit *j);
void     uam_jit_fp_count(uam_jit *j);
uint64_t uam_jit_fp_cold(const uam_jit *j);

/* The native V ops (docs/uam-isa.md 7.9): the level of host instructions they are made of,
 * each level all of those before it; an operation without a sequence there is a call of its
 * function in vop.c. On x86-64 the host's best, SSE2 under UAM_JIT_BASELINE; on AArch64
 * NEON, always there. UAM_JIT_VNATIVE=N in the environment lowers it to N (0: calls only).
 * uam_jit_vops: how many V ops this JIT compiled natively and as calls. */
enum { UAM_JIT_V_CALLS, UAM_JIT_V_SSE2, UAM_JIT_V_SSSE3, UAM_JIT_V_SSE41, UAM_JIT_V_SSE42,
       UAM_JIT_V_AVX2, UAM_JIT_V_NEVER, UAM_JIT_V_NEON = 1 };
unsigned uam_jit_vlevel(const uam_jit *j);
void     uam_jit_vops(const uam_jit *j, unsigned long *native, unsigned long *called);

#endif /* UAM_JIT_H */
