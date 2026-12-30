/*
 * uam/cpu.h - Hart state owned by the core.
 *
 * `uam_cpu` is the ISA-neutral part of a hardware thread (docs/uam-isa.md
 * section 2): pc, register file, instruction counter, exclusive reservation,
 * exit request. ISA-specific state (CSRs, privilege details) lives behind
 * `isa_state`, owned by the ISA module.
 *
 * The functions declared here are the core services an ISA module may call.
 *
 * Dependencies: common.h (struct uam_bus, the core's, is forward-declared only).
 */
#ifndef UAM_CPU_H
#define UAM_CPU_H

#include "uam/common.h"

struct uam_bus;
struct uam_isa;
typedef struct uam_hart uam_hart;
typedef struct uam_brick uam_brick;
struct uam_clock;
struct uam_tcache;
struct uam_fp_arch;

typedef struct uam_reservation {
    bool     valid;
    uint64_t addr;
    unsigned size;   /* bytes */
} uam_reservation;

/* Data-TLB for the JIT's inline load/store fast path: guest virtual page -> host
 * address of RAM/ROM backing it. Read and write sets are separate (the write set
 * excludes read-only pages, and holds pages with translated code only under a tag the
 * plain probe cannot match: the JIT checks their code lines first). There are
 * UAM_DTLB_SETS of each, one per privilege class the JIT has seen (isa->xlate_class:
 * the part of cpu->priv that data translation depends on), so that a change of
 * privilege level keeps what each level filled. All are flushed whenever a mapping or
 * translation changes (uam_cpu_dtlb_flush); a set is also flushed when the JIT hands it
 * to another class. A miss falls back to the bus.
 *
 * Entry i of array a (UAM_DTLB_RT .. UAM_DTLB_WB) of set s is the uint64_t at byte
 * UAM_DTLB_ARRAY(s, a) + i * UAM_DTLB_STRIDE of cpu->dtlb: contiguous arrays on an
 * x86-64 host (scaled-index addressing), interleaved on an AArch64 host (one base
 * register reaches every array within a load's immediate offset). */
#define UAM_DTLB_BITS 10u
#define UAM_DTLB_SIZE (1u << UAM_DTLB_BITS)
#define UAM_DTLB_SETS 4u
enum { UAM_DTLB_RT, UAM_DTLB_RB, UAM_DTLB_WT, UAM_DTLB_WB };   /* read/write tag/base */
#if defined(__aarch64__)
#define UAM_DTLB_STRIDE      (32u * UAM_DTLB_SETS)
#define UAM_DTLB_ARRAY(s, a) (8u * (4u * (s) + (a)))
#else
#define UAM_DTLB_STRIDE      8u
#define UAM_DTLB_ARRAY(s, a) (8u * UAM_DTLB_SIZE * (4u * (s) + (a)))
#endif
#define UAM_DTLB_NONE UINT64_MAX   /* a tag no guest page number can equal */
/* A write-set tag with this bit is a page that holds translated code (the JIT's code
 * probe, jit_impl.h). */
#define UAM_DTLB_CODE (UINT64_C(1) << 62)

/* The most earlier B values UAM_OP_COV folds into an index (an N-gram of N = 8). */
#define UAM_COV_HIST_MAX 7u

/*
 * The shape of the coverage history: how many earlier B values fold into each index,
 * and how each is rotated first. All zero is the classic one-predecessor edge (the
 * bucket is the block's hash xor the previous block's shifted one). rot[j] rotates hist[j] left within the map's width (0: no rotation);
 * it must be below log2(map size).
 */
typedef struct uam_cov_history {
    uint32_t depth;                   /* 1..UAM_COV_HIST_MAX; 0 means 1 */
    uint8_t  rot[UAM_COV_HIST_MAX];
} uam_cov_history;

/*
 * Edge-coverage state read and written by UAM_OP_COV (docs/uam-isa.md section 7.5;
 * uam_cov_count below is the reference):
 *     idx = A;  for j < depth: idx ^= rot[j] ? rotl(hist[j], rot[j]) : hist[j]
 *     idx &= mask;  if (map[idx] != 0xff) map[idx]++
 *     hist[depth-1..1] = hist[depth-2..0];  hist[0] = B
 * with rotl(v, r) = ((v << r) | (v >> (bits - r))) & mask in 32-bit arithmetic.
 * `map` has mask + 1 bytes (a power of two). depth 0 means 1, so { .map, .mask } alone
 * is the classic edge (`prev` is hist[0]). Set the history with uam_cov_state_init;
 * uam_coverage_create checks it. mask, depth, bits and rot are fixed while coverage
 * is on (the JIT compiles the shape in): to change them, remove the coverage instrument
 * and create it again. The state belongs to whoever enabled coverage (coverage.h); it is
 * never part of a snapshot.
 *
 * skip_repeat (also part of the shape) counts a site only when it is not the site
 * that counted last: back-to-back executions of one site, such as a loop with no
 * other site in it, count once, and no edge from a site to itself is ever made. This
 * is the emit stream of a trap-and-rearm coverage runtime (one that disarms a site
 * when it fires and re-arms the one before it). last_pc is that site's pc
 * (UAM_COV_NO_PC: none yet); it is not history and uam_cov_reset_prev keeps it.
 */
#define UAM_COV_NO_PC UINT64_MAX

/*
 * Buckets an iteration touched: every index whose map byte went from 0 to 1, in the
 * order first hit, so that a fuzzer reads and clears the map in O(buckets touched)
 * instead of O(map size). Shared by the processors of a machine (one map). Past `cap`
 * entries `overflow` is set and the list stops growing: read the whole map then. The
 * owner empties it (n = 0, overflow = false) whenever it clears the map.
 */
typedef struct uam_cov_touched {
    uint32_t *idx;
    uint32_t  n, cap;
    bool      overflow;
} uam_cov_touched;

/*
 * Block coverage's contexts (uam_coverage_create_blocks with contexts set, coverage.h:
 * a block that resumes mid-way does not count). An interrupt
 * taken while a covered block is the next to run saves the history here and starts
 * the handler with an empty one. An exception return (a COV with UAM_COV_ERET, which
 * the pass puts before every EXIT of kind EXC_RETURN) lets the next COV restore the
 * newest context saved at its pc, so where an interrupt happened to land does not leak
 * into the interrupted code's buckets, nor the interrupted code into the handler's.
 * Only an exception return restores: code that merely reaches a saved pc later (the
 * handler switched tasks and never returned) keeps its own history, and a task that an
 * interrupt suspended gets its own back when a later exception return resumes it.
 */
#define UAM_COV_IRQ_MAX 8u

typedef struct uam_cov_irq_ctx {
    uint64_t resume_pc;
    uint64_t last_pc;
    uint64_t skip_pc;
    uint32_t hist[UAM_COV_HIST_MAX];
} uam_cov_irq_ctx;

typedef struct uam_cov_state {
    uint8_t  *map;
    uint32_t  mask;
    uint32_t  depth;                  /* 0..UAM_COV_HIST_MAX; 0 means 1 */
    uint32_t  bits;                   /* log2(mask + 1); used by rotation */
    uint8_t   rot[UAM_COV_HIST_MAX];
    union {
        uint32_t prev;                /* hist[0], the newest */
        uint32_t hist[UAM_COV_HIST_MAX];
    };
    bool      skip_repeat;
    uint64_t  last_pc;                /* with skip_repeat: the site that counted last */
    /* Block coverage's contexts (see uam_cov_irq_ctx). `pending` is nonzero while
     * skip_pc or eret is set: the next COV then goes through uam_cov_count_slow
     * (the core's), every other one through uam_cov_count. */
    uint8_t   pending;
    uint8_t   eret;                   /* an exception return ran since the last COV */
    bool      contexts;               /* resumes and interrupts are handled */
    uint8_t   n_irq;
    uint64_t  skip_pc;                /* the next COV, if at this pc, does not count */
    uam_cov_irq_ctx irq[UAM_COV_IRQ_MAX];
    uam_cov_touched *touched;         /* optional */
} uam_cov_state;

/* A state for a map of `map_size` bytes (a power of two) and the history shape `h`
 * (NULL: the classic one-predecessor edge). */
static inline void uam_cov_state_init(uam_cov_state *s, uint8_t *map, uint32_t map_size,
                                      const uam_cov_history *h)
{
    *s = (uam_cov_state){ .map = map, .mask = map_size - 1, .last_pc = UAM_COV_NO_PC,
                          .skip_pc = UAM_COV_NO_PC };
    while (s->bits < 32 && (UINT64_C(1) << s->bits) < map_size)
        s->bits++;
    if (h) {
        s->depth = h->depth;
        for (unsigned j = 0; j < UAM_COV_HIST_MAX; j++)
            s->rot[j] = h->rot[j];
    }
}

/* Forget the history and the block contexts, e.g. at the start of a fuzz iteration. */
static inline void uam_cov_reset_prev(uam_cov_state *s)
{
    for (unsigned j = 0; j < UAM_COV_HIST_MAX; j++)
        s->hist[j] = 0;
    s->pending = 0;
    s->eret = 0;
    s->n_irq = 0;
    s->skip_pc = UAM_COV_NO_PC;
}

static inline void uam_cov_touch(uam_cov_touched *t, uint32_t idx)
{
    if (t->n < t->cap)
        t->idx[t->n++] = idx;
    else
        t->overflow = true;
}

/* One UAM_OP_COV A, B at guest pc `pc`: the reference the interpreter runs and the JIT
 * matches. */
static inline void uam_cov_count(uam_cov_state *s, uint64_t pc, uint32_t a, uint32_t b)
{
    if (s->skip_repeat) {
        if (s->last_pc == pc)
            return;
        s->last_pc = pc;
    }
    const uint32_t d = s->depth ? s->depth : 1;
    uint32_t idx = a;
    for (uint32_t j = 0; j < d; j++) {
        uint32_t v = s->hist[j], r = s->rot[j];
        idx ^= r ? ((v << r) | (v >> (s->bits - r))) & s->mask : v;
    }
    idx &= s->mask;
    const uint8_t v = s->map[idx];
    if (v != 0xff) {
        s->map[idx] = (uint8_t)(v + 1);
        if (!v && s->touched)
            uam_cov_touch(s->touched, idx);
    }
    for (uint32_t j = d - 1; j > 0; j--)
        s->hist[j] = s->hist[j - 1];
    s->hist[0] = b;
}

/*
 * The hart's float context (the F profile, docs/uam-isa.md section 7.8): what its F ops
 * compute under and the flags they raised, beside the register file and never in it. A
 * snapshot does not save it: it is folded into the ISA's status register before every save
 * (uam_cpu_fp_fold) and cleared by a restore.
 *   arch  the architecture's fixed rules (isa->fp_arch), set at sealing; NULL on a hart
 *         whose ISA declares no F profile
 *   acc   the UAM_FP_* flags (uam/fp.h) ORed by every F op since the last fold
 *   last  the flag word of the last F op with UAM_F_REPORT, with UAM_FP_LAST_SET; an F op
 *         with UAM_F_REPORT_OR ORs its flags in instead (and UAM_FP_LAST_SET); 0 when none
 *         ran since the last fold
 *   res   the result word: the class (UAM_FP_C_*, uam/fp.h) of the last F op's result with
 *         UAM_F_RCLASS in its bits 0..4, with UAM_FP_RES_CLASS_SET; the outcome (UAM_FP_LT,
 *         _EQ, _GT, _UN) of the last FCMP with UAM_F_RCMP since then in its bits 8..9, with
 *         UAM_FP_RES_CMP_SET (an RCLASS op clears this field, an RCMP op leaves the class
 *         field as it is); 0 when neither ran since the last fold
 * The three kinds of report an ISA's fold tells apart this way (docs/uam-isa.md 7.8): a
 * result report (REPORT and RCLASS: the op replaces the last flags, the result class and
 * the compare outcome), a flags report (REPORT: the last flags only) and a compare report
 * (RCMP: the compare outcome only).
 */
#define UAM_FP_LAST_SET      (1u << 31)
#define UAM_FP_RES_CLASS     0x1Fu
#define UAM_FP_RES_CLASS_SET (1u << 5)
#define UAM_FP_RES_CMP_SHIFT 8u
#define UAM_FP_RES_CMP       (3u << UAM_FP_RES_CMP_SHIFT)
#define UAM_FP_RES_CMP_SET   (1u << 10)

typedef struct uam_cpu_fp {
    const struct uam_fp_arch *arch;
    uint32_t                  acc;
    uint32_t                  last;
    uint32_t                  res;
} uam_cpu_fp;

typedef struct uam_cpu {
    uint64_t              pc;
    uint8_t              *regfile;
    size_t                regfile_size;
    uint64_t              icount;          /* instructions issued (IMARKs executed), on every clock */
    /* The deadline and the native stop are in the unit of the clock the hart counts on:
     * instructions (icount) on the instruction clock, cycles (`cycles`, below) on a cycle
     * clock. */
    uint64_t              icount_deadline; /* stop at an IMARK once the count reaches this */
    bool                  exit_request;    /* stop at the next IMARK (section 9) */
    /* For native code: exit_request ? 0 : icount_deadline, so that one test per IMARK
     * covers both. The JIT sets it on entry and reads it there and after every call it
     * makes out of native code; uam_cpu_request_exit zeroes it. */
    uint64_t              icount_stop;
    bool                  waiting;         /* idle in WAIT until isa->irq_wakeup() */
    unsigned              priv;            /* current privilege level (ISA-defined); translated
                                            * code is only reused at the same level */
    /* A second key, owned by the ISA, for state a lifter bakes into the code it emits that
     * the pc and priv do not determine: translated code is only reused while this is equal
     * (0 for an ISA that has nothing to put here). An ISA that changes it requests an exit
     * (uam_cpu_request_exit), as for a change of priv. */
    uint64_t              code_key;
    uint32_t              xlate_gen;       /* bumped by uam_cpu_xlate_changed() */
    /* Bumped by every uam_cpu_xlate_changed_page() and uam_cpu_xlate_appeared_page(): a
     * snapshot restore that finds it moved drops every translation (snapshot.c). */
    uint32_t              xlate_pages;
    /* The executor's translation cache, which uam_cpu_xlate_changed_page asks whether
     * code was fetched through a page (NULL: assume so). */
    struct uam_tcache    *code_cache;
    /* isa->translate has answered from tables in guest memory (neither uam_xlate.fixed
     * nor .regs_only) since the last uam_cpu_xlate_changed: translations that memory
     * going back to other contents would change may be cached. While it is false, what
     * is cached holds until the next uam_cpu_xlate_changed, and a snapshot restore that
     * finds xlate_gen unmoved keeps it (snapshot.c). */
    bool                  xlate_tables;
    /* The hart's index in its machine (uam_hart_index; 0 for a processor set up without a
     * machine). Traces name a processor by its hart's name, "cpuN" by this index for one
     * of no hart. The id its guest reads (mhartid, MPIDR,
     * PIR, ...) is another value: uam_cpu_arch_id. */
    unsigned              index;
    uam_reservation       resv;
    struct uam_bus       *bus;
    /* The clock the hart counts on (uam_hart_clock): an ISA module reads time and arms its
     * own timers (MIPS Count/Compare, a time base) on it with uam_clock_now, uam_clock_arm
     * and uam_clock_cancel (clock.h). NULL for a processor built outside a machine. */
    struct uam_clock     *clock;
    const struct uam_isa *isa;
    void                 *isa_state;
    uam_cov_state        *cov;      /* UAM_OP_COV target; NULL while coverage is off */
    struct uam_cmp_state *cmp;      /* UAM_OP_CMPLOG target (cmp.h); NULL: CMPLOG does nothing */
    struct uam_frame_state *frames; /* UAM_OP_FRAME target (frames.h); NULL: FRAME does nothing */
    /* JIT data-TLB (see above). tag = guest vpage, base = host_page - vpage*4096.
     * dtlb_clean: bit s set if set s holds no entry (cleared by a fill), so a flush
     * skips it; 0 claims nothing. dtlb_shift[s]: log2 of the largest mapping an entry of
     * set s came from (uam_xlate.page_shift; UAM_PAGE_SHIFT or less: pages), which a
     * page invalidation must drop whole. */
    uint64_t              dtlb[4 * UAM_DTLB_SETS * UAM_DTLB_SIZE];
    uint8_t               dtlb_clean;
    uint8_t               dtlb_shift[UAM_DTLB_SETS];
    uint64_t              dtlb_flushes;    /* flushes of it, whole or one set (statistics) */
    /* Diagnostics. insn_pc: the guest instruction executing now, exact while it makes a
     * bus access, a system register access or a helper call (the executors set it; between
     * blocks it is the next instruction to run). It is what uam_origin_get reports. obs:
     * the observers of this processor (uam_cpu_observer structs, uam_hart_add_cpu_observer;
     * a subscriber list, common.h); obs.live is 0 when nothing watches. */
    uint64_t              insn_pc;
    uam_subs              obs;
    /* Bumped each time a snapshot restores this processor: the executor tells a hook that
     * restored the state (keep what came with it) from one that moved the pc (pc_moved). */
    uint32_t              restores;
    /* Set when the processor's world is sealed (uam/world.h): from then on the CPU model,
     * which decides what the lifter emits, is fixed (uam_cpu_model_check). */
    bool                  model_fixed;
    /* The hart's byte order, UAM_ACC_LE or UAM_ACC_BE (uam_hart_big_endian: its ISA's
     * fixed order, or the one its board chose; of a switchable ISA, the order it resets
     * to), and that of its instruction fetch (fetch_endian: the ISA's fixed fetch order,
     * else the same). Set before sealing and fixed thereafter; a module reads them where
     * it sets up (its reset), never per instruction. */
    uint8_t               endian;
    uint8_t               fetch_endian;
    /* The processors of one machine form a ring through next_hart (a lone one points at
     * itself), for what an instruction does to every processor of its machine (a TLB
     * invalidation broadcast). uam_machine_add_hart links it; NULL
     * (a processor set up without a machine) means alone. */
    struct uam_cpu       *next_hart;
    /* The brick that stands for this processor in its machine (hart.h), which the ISA's
     * callbacks to a board pass on; NULL for a processor set up without a machine. */
    uam_hart             *hart;
    /* Statistics of changes of translation (uam_exec_stats, hart.h), each counted where a
     * change is already slow, never on a path native code or the interpreter's loop takes
     * per instruction. Not state: a snapshot neither saves nor restores them. Last in the
     * struct: no offset native code uses moves.
     *   xlate_full      uam_cpu_xlate_changed calls
     *   xlate_switches  address-space switches, counted by the ISA where its guest
     *                   switches (x86 CR3 loads, PowerPC segment register writes, MIPS
     *                   ASID changes); on a hart whose caches are flushed each is also a
     *                   full change
     *   xlate_page_calls      uam_cpu_xlate_changed_page calls
     *   xlate_page_code       of those, the ones that moved xlate_gen
     *   xlate_page_unbounded  of those, the ones that moved it only because a block that
     *                         is not remappable was cached (uam_tcache.n_unbounded)
     *   isa_walks       translations the ISA made from guest tables after its own cache
     *                   missed (x86 page walks, classic PowerPC BAT and hashed-table
     *                   lookups)
     *   dtlb_page_drops data-TLB entries page changes dropped (a full change empties the
     *                   data TLB uncounted: counting would read every entry)
     *   dtlb_kept       data-TLB entries uam_cpu_xlate_changed_scopes kept: on a hart
     *                   whose caches are kept (hart.h), the entries of the other scopes in
     *                   the sets it visited (an entry a page change dropped counts until its
     *                   slot is filled again); a change of scopes no entry holds keeps every
     *                   entry uncounted */
    uint64_t              xlate_full;
    uint64_t              xlate_switches;
    uint64_t              xlate_page_calls;
    uint64_t              xlate_page_code;
    uint64_t              xlate_page_unbounded;
    uint64_t              isa_walks;
    uint64_t              dtlb_page_drops;
    uint64_t              dtlb_kept;
    /* Harts whose caches are kept (hart.h): the scope of each data-TLB entry, a byte per
     * entry (UAM_DTLB_SETS sets, read entries then write entries; 0xFF for one no fill has
     * noted since its scope last changed or its set was emptied), the first member of the
     * core's state of those harts (it lists each scope's entries, so a scoped change
     * visits only the entries it drops); and the scopes some entry holds (bit n - 1:
     * scope n; every bit once an entry of scope 0 is held, which has no bit of its own;
     * 0 while every entry held is of scope 0 and filled since the data TLB held nothing,
     * none of them listed: a scoped change drops them all). NULL and 0 on other harts. Last in the struct: no offset native code uses moves. */
    uint8_t              *dtlb_scope;
    uint64_t              dtlb_scopes;
    /* On a cycle clock: this hart's time, in its clock's cycles; it advances by the cost of
     * what the hart runs. Not read on the instruction clock, where time is the instruction
     * count (sched.h). Last in the struct: no offset native code uses moves. */
    uint64_t              cycles;
    /* The float context of the F profile (uam_cpu_fp above). Last in the struct: no offset
     * native code uses moves. */
    uam_cpu_fp            fp;
} uam_cpu;

/*
 * Observers of one processor, for tracing and bring-up diagnostics (all optional).
 * sysreg: after each SYSRD / SYSWR (isa->sysreg_read / sysreg_write), with the ISA's
 *   register id, the value read or written and the handler's status (not UAM_OK: the
 *   access raises UAM_EXC_SYSREG). cpu->insn_pc is the instruction.
 * irq_input: an interrupt input line of the processor changed level (uam_cpu_irq_sink),
 *   before the ISA sees it.
 * exception: a synchronous exception is about to be taken (after the exception hook let
 *   it through), with cpu->icount where it happened.
 * interrupt: the processor entered an interrupt handler at handler_pc from from_pc;
 *   lines is isa->irq_lines (0 where the ISA does not say).
 */
struct uam_exception;
typedef struct uam_cpu_observer {
    void  (*sysreg)(void *ctx, struct uam_cpu *cpu, uint32_t id, bool write, uint64_t val,
                    uam_status st);
    void  (*irq_input)(void *ctx, struct uam_cpu *cpu, unsigned line, int level);
    void  (*exception)(void *ctx, struct uam_cpu *cpu, const struct uam_exception *exc);
    void  (*interrupt)(void *ctx, struct uam_cpu *cpu, uint64_t from_pc, uint64_t handler_pc,
                       uint64_t lines);
    void   *ctx;
} uam_cpu_observer;

/* Hand an event to every observer of the processor with that callback, in the order they
 * were added: what the executors and ISA modules call (one line, as cheap as a NULL test
 * when nothing watches). */
void uam_cpu_observe_sysreg_(uam_cpu *cpu, uint32_t id, bool write, uint64_t val, uam_status st);
void uam_cpu_observe_irq_input_(uam_cpu *cpu, unsigned line, int level);
void uam_cpu_observe_exception_(uam_cpu *cpu, const struct uam_exception *exc);
void uam_cpu_observe_interrupt_(uam_cpu *cpu, uint64_t from_pc, uint64_t handler_pc,
                                uint64_t lines);

static inline void uam_cpu_observe_sysreg(uam_cpu *cpu, uint32_t id, bool write, uint64_t val,
                                          uam_status st)
{
    if (cpu->obs.live)
        uam_cpu_observe_sysreg_(cpu, id, write, val, st);
}

static inline void uam_cpu_observe_irq_input(uam_cpu *cpu, unsigned line, int level)
{
    if (cpu->obs.live)
        uam_cpu_observe_irq_input_(cpu, line, level);
}

static inline void uam_cpu_observe_exception(uam_cpu *cpu, const struct uam_exception *exc)
{
    if (cpu->obs.live)
        uam_cpu_observe_exception_(cpu, exc);
}

static inline void uam_cpu_observe_interrupt(uam_cpu *cpu, uint64_t from_pc, uint64_t handler_pc,
                                             uint64_t lines)
{
    if (cpu->obs.live)
        uam_cpu_observe_interrupt_(cpu, from_pc, handler_pc, lines);
}

/* Entry i of array a of data-TLB set s (see UAM_DTLB_ARRAY). */
static inline uint64_t *uam_cpu_dtlb_ent(uam_cpu *cpu, unsigned s, unsigned a, unsigned i)
{
    return (uint64_t *)(void *)((char *)cpu->dtlb + UAM_DTLB_ARRAY(s, a) + (size_t)i * UAM_DTLB_STRIDE);
}

/* Empty data-TLB set s. */
static inline void uam_cpu_dtlb_flush_set(uam_cpu *cpu, unsigned s)
{
    for (unsigned i = 0; i < UAM_DTLB_SIZE; i++)
        *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_RT, i) = *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_WT, i) = UAM_DTLB_NONE;
    cpu->dtlb_clean |= (uint8_t)(1u << s);
    cpu->dtlb_shift[s] = 0;
}

static inline void uam_cpu_dtlb_flush(uam_cpu *cpu)
{
    cpu->dtlb_flushes++;
    cpu->dtlb_scopes = 0;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        if (!(cpu->dtlb_clean & 1u << s))
            uam_cpu_dtlb_flush_set(cpu, s);
}

/* The entries for stores only: for a change that withdraws direct write access and
 * leaves what is mapped where as it was (bus->write_gen). */
static inline void uam_cpu_dtlb_flush_writes(uam_cpu *cpu)
{
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        if (!(cpu->dtlb_clean & 1u << s))
            for (unsigned i = 0; i < UAM_DTLB_SIZE; i++)
                *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_WT, i) = UAM_DTLB_NONE;
}

/* Ask the hart to leave its current block at the next instruction boundary
 * (and stop the JIT from chaining into another block). The run loop clears it
 * before every block it dispatches. Call it on anything the run loop must act
 * on between blocks: in particular every change that can make isa->irq_take()
 * newly succeed (isa.h). */
static inline void uam_cpu_request_exit(uam_cpu *cpu)
{
    cpu->exit_request = true;
    cpu->icount_stop = 0;   /* native code reads it after the call that led here */
}

/* For an ISA's helper in front of a call instruction that raises no exception (isa.h,
 * uam_lift_calls): the call offered to the instruments that answer calls (calls.h): the
 * instruction's class, number, pc and the pc behind it, and the static cycles its own cost counts
 * on a cycle clock, which the block has charged. false: declined, nothing changed, the
 * instruction runs as ever. true: answered (or a handler broke its contract, and the run
 * stops), cpu->pc where the hart goes on: the helper completes what else the instruction leaves
 * and returns a failure (UAM_ERR_FAULT), which here raises no exception but leaves the block
 * there, for the run loop. The instruction has cost its static cycles; none of its accesses is
 * made. */
bool uam_cpu_offer_call(uam_cpu *cpu, unsigned cls, uint64_t number, uint64_t pc, uint64_t next,
                        uint32_t cycles);

/* The ISA's virtual-to-physical mapping changed (e.g. a TLB write or an
 * address-space-id switch). Code translated through non-fixed mappings
 * (uam_xlate.fixed == false) is discarded before it runs again. */
static inline void uam_cpu_xlate_changed(uam_cpu *cpu)
{
    cpu->xlate_full++;
    cpu->xlate_gen++;
    cpu->xlate_tables = false;   /* nothing translated before this is still cached */
    uam_cpu_dtlb_flush(cpu);
    uam_cpu_request_exit(cpu);
}

/* The ISA's translations of the scopes in `scopes` changed (bit n - 1: scope n), and
 * those of scope 0 (isa.h, uam_xlate.scope); the rest still hold. On a hart whose caches
 * are kept (hart.h): xlate_gen moves and an exit is requested as by
 * uam_cpu_xlate_changed, the data-TLB entries of those scopes go and the others stay,
 * and xlate_tables stays as it was. On any other hart: uam_cpu_xlate_changed. The ISA
 * drops its own walk cache by the same rule. */
void uam_cpu_xlate_changed_scopes(uam_cpu *cpu, uint64_t scopes);

/* The ISA's mapping of the page holding vaddr changed, whatever that mapping's size (an
 * invalidation that names an address or a single TLB entry; call it for each page such
 * an entry covered and covers). The JIT's data-TLB entries that mapping may have made
 * go. Code translated through it is discarded before it runs again, as by
 * uam_cpu_xlate_changed, but only if the executor's translation cache holds code fetched
 * through a mapping that may contain vaddr, or code whose translation stopped at a fetch
 * that failed: otherwise translated code keeps its links.
 * Every answer isa->translate gives through a mapping larger than a page must report its
 * size (uam_xlate.page_shift) for an ISA that calls this. */
void uam_cpu_xlate_changed_page(uam_cpu *cpu, uint64_t vaddr);

/* The page holding vaddr gained a translation where it had none (a TLB entry written over
 * a page that no entry mapped): call it instead of uam_cpu_xlate_changed_page for such a
 * page, and only when the ISA knows nothing translated it before. Nothing cached can hold
 * a translation the page did not have: no data-TLB entry goes, and translated code goes
 * only if the executor's translation cache holds a block whose translation stopped at a
 * fetch that failed (which may have been this page's). Mappings larger than a page are as
 * for uam_cpu_xlate_changed_page. */
void uam_cpu_xlate_appeared_page(uam_cpu *cpu, uint64_t vaddr);

/* Signal sink that forwards an interrupt line into isa->irq_input() of the processor a
 * hart stands for: the sink of the hart's input ends (uam_cpu_brick), which a board wires
 * by name ("hart0:mei"); a test or a tool may call it directly. */
void uam_cpu_irq_sink(void *hart, unsigned line, int level);

/* Set the pc from outside the guest (a rule, a debugger, a hook that emulates code):
 * when it changes, the ISA drops state carried across a block boundary for the
 * instruction group the old pc was in (isa->pc_moved). */
void uam_cpu_set_pc(uam_cpu *cpu, uint64_t pc);

/* The hart's registers were written from outside the guest: the ISA recomputes what
 * translated code is made for (cpu->priv, cpu->code_key: a float control register's
 * enables, a segment base, a register bank) from them, as the guest's own write of the
 * register would leave it (isa->regs_written; nothing for an ISA without one). The core
 * calls it after every write it makes for a tool (uam_hart_reg_write, the debugger's
 * register view: gdb, the monitor, the rules engine) and after the pc hooks of an arrival
 * and the calls a run was asked for (uam_exec_request_call) have run, so a hook that writes
 * the register file with uam_cpu_reg_write needs nothing more; a board that writes it
 * anywhere else (between runs) calls this after its writes. */
void uam_cpu_regs_written(uam_cpu *cpu);

/* For an ISA's CPU model setter (uam_<isa>_configure and the like), before it changes
 * anything: UAM_OK until the processor's world is sealed. From then on translated code
 * reflects the model, so the setter must fail: this logs one "fit:" error naming the hart
 * and `setter` and returns UAM_ERR_SEALED. */
uam_status uam_cpu_model_check(const uam_cpu *cpu, const char *setter);

/* Before anything outside native code reads or writes the hart's state (a save or state
 * digest, a dump, a debugger's or the monitor's register access, a switch to the hart): merge
 * the flags its F ops accumulated (cpu->fp) into its ISA's status register (isa->fp_fold)
 * and clear them. Nothing is done on a hart whose F ops raised and reported nothing since
 * the last fold, nor on one whose ISA declares no fold. */
void uam_cpu_fp_fold(uam_cpu *cpu);

/* Side-effect-free read of guest memory (instruction bits for tval, debugger). */
uam_status uam_cpu_peek(uam_cpu *cpu, uint64_t addr, unsigned size, uint64_t *val);

/* The processor a hart (hart.h) stands for: what an ISA module's public functions, which
 * take the hart, work on (NULL for NULL). The other way: cpu->hart (uam_cpu_hart). */
uam_cpu *uam_hart_cpu(uam_hart *h);
static inline uam_hart *uam_cpu_hart(const uam_cpu *cpu) { return cpu->hart; }
/* The id the processor's guest reads as its own (mhartid, MPIDR's Aff0, EBase.CPUNum, PIR,
 * the x86 bootstrap processor being id 0): its hart's (uam_hart_arch_id), which is the
 * hart's index unless the board set another; cpu->index for a processor of no hart. For an
 * ISA module's system register reads and resets, never on a per-instruction path. */
uint64_t uam_cpu_arch_id(const uam_cpu *cpu);
/* The hart's brick (a hart begins with its uam_brick), where an ISA module's init
 * publishes the hart's line ends (wire.h): its interrupt inputs, each into
 * uam_cpu_irq_sink with the hart as context, and the lines the module drives; and declares
 * its port ends (port.h), the references it calls through kept in its ISA state. NULL for
 * a processor of no hart, which publishes nothing. */
static inline uam_brick *uam_cpu_brick(const uam_cpu *cpu)
{
    return cpu->hart ? (uam_brick *)(void *)cpu->hart : NULL;
}

/* Register-file accessors for ISA modules and tools. A tool's write from outside a pc hook
 * is followed by uam_cpu_regs_written (above). */
static inline uint64_t uam_cpu_reg_read(const uam_cpu *cpu, uint32_t off, unsigned width)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < width / 8; i++)
        v |= (uint64_t)cpu->regfile[off + i] << (8 * i);
    return v;
}

static inline void uam_cpu_reg_write(uam_cpu *cpu, uint32_t off, unsigned width, uint64_t v)
{
    for (unsigned i = 0; i < width / 8; i++)
        cpu->regfile[off + i] = (uint8_t)(v >> (8 * i));
}

#endif /* UAM_CPU_H */
