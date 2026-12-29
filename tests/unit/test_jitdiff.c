/*
 * test_jitdiff.c - Differential test of the JIT (src/exec/jit*.c) against the
 * reference interpreter (src/exec/interp.c), op by op and on random blocks.
 *
 * The interpreter running the unoptimized block is the reference. Each block also
 * runs on the interpreter after uam_optimize, and on the JIT before and after the
 * optimizer, with an empty data-TLB (bridge paths) and a warm one (inline paths).
 * Every run starts from the same state and must end with the same block result, the
 * same register file, RAM, icount, clock and reservation, and the same log of observable
 * events: each device access, sysreg access and state-reading helper call records
 * the address/id, the value, a hash of the register file and the clock's now at that
 * moment, so guest state and time must also agree at every point where something
 * outside the block can see them.
 *
 * Level A runs every pure op at every valid width with temp and immediate operands
 * over edge and random values. Level C runs fixed shapes the optimizer rewrites
 * (overwritten register writes, flags read back, CSE, narrow reads of known wider
 * values) over random register files.
 * Level D runs shapes of register writes the JIT defers across instructions (replayed
 * where the block may stop) under every stop condition below.
 * Level B runs random verified blocks: guards, CONT and
 * BREAK imarks, loads/stores (LE/BE, aligned, exclusive, page-crossing, faulting,
 * MMIO), AMO/CAS, helpers, sysregs, traps, and exits to constant and computed pcs.
 * Each one runs with every instruction deadline, with an exit already requested, and
 * with the device requesting an exit at its first and second access.
 * Level F runs level B's blocks with F-profile ops among them (docs/uam-isa.md section
 * 7.8): every op, both formats, random aux bits (the reports that replace last, OR into it,
 * store the result's class or a compare's outcome, and RF32 results widened among them),
 * operands (float edge values among them) and environments (immediate, computed from the
 * register file as a lifter does, shared between ops, absent for a compare), under a rule
 * set drawn per block and with something in the hart's flag words already; the flag words
 * (cpu->fp.acc, last, res) must agree too.
 * Level V runs level B's blocks with V-profile ops among them (section 7.9): every
 * operation on the slots the other register accesses use, so that deferred and
 * overwritten PUTs and forwarded GETs meet them, and what calls C (which spoils the host's
 * vector registers, spoil_vectors) comes between two uses of a slot.
 *
 *   test_jitdiff [blocks [seed]]     (default 3000 blocks, seed 1; meson compile -C build jitdiff-soak
 *                                     runs many more)
 *
 * The time part (after the summary line of the above) runs the same comparisons on a
 * hart on a cycle clock (REDESIGN 19.7): the interpreter's cycle form against the JIT's.
 * Its blocks carry random static costs (1 to 4095) and dynamic ones (UAM_OP_COST, guarded
 * and computed), its clock a random ratio to the root (at ratio 1 the scheduler counts the
 * hart's cycles, otherwise a shadow of them), its deadlines are in cycles, and every run
 * must also end with the same cycles and its events at the same time; the observer device
 * stalls the hart now and then (as uam_device_stall does), which native code must see
 * when the bridge returns. Level T: random blocks of level B with every deadline up to the
 * block's cost and random ones beyond (level TF: so with F ops); level TC and TD: level C's and level D's patterns
 * so; level TL: long blocks (a pending count past 127); level TR: rings of such blocks run
 * as the run loop runs them, chained and linked, with timers armed on the
 * root that fire between blocks: both backends must stop where the other does and fire
 * the timers in the same order at the same time.
 *
 * A failure prints the seed and a shrunk block (instructions deleted while the
 * failure persists).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/device.h"
#include "uam/exec.h"
#include "uam/fp.h"
#include "uam/ir.h"
#include "uam/isa.h"
#include "uam/sched.h"

#include "../../src/exec/jit.h"

#define REGFILE    256u
#define ADDR_SLOTS 192u          /* regfile bytes 192..255: eight address slots */
#define RAM_BASE   0x10000u
#define RAM_SIZE   0x4000u
#define ROM_BASE   0x30000u
#define ROM_SIZE   0x1000u
#define DEV_BASE   0x40000u
#define DEV_SIZE   0x1000u
#define HOLE       0x50000u
#define ICOUNT0    1000u
#define NONE       UAM_REF_NONE

static int failures, checks;
static bool timed;   /* the time part: the hart on a cycle clock (cnode, below) */

/* ---- deterministic randomness ------------------------------------------------- */

static uint64_t rng_state;
static uint64_t rnd(void)
{
    uint64_t x = rng_state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static unsigned rn(unsigned n) { return (unsigned)(rnd() % n); }
static bool chance(unsigned pct) { return rn(100) < pct; }

static const unsigned widths[] = { 1, 8, 16, 32, 64 };

/* An "interesting" value of width w: an edge case most of the time. */
static uint64_t val(unsigned w)
{
    const uint64_t m = uam_mask(w), smin = UINT64_C(1) << (w - 1);
    const uint64_t edge[] = { 0, 1, 2, m, m - 1, smin, smin - 1, smin + 1, w - 1, w, w + 1,
                              255, 256, 0x10, 0x7F, 0x80, 63, 64, 2 * w };
    if (chance(60))
        return edge[rn(UAM_ARRAY_LEN(edge))] & m;
    return rnd() & m;
}

/* ---- the observable world: hash, event log -------------------------------- */

static uam_cpu   cpu;
static uint8_t   regfile[REGFILE];
static uam_sched sched;
static uam_cycle_node cnode;   /* the time part's cycle clock, of cpu.cycles */

static uint64_t regfile_hash(void)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned i = 0; i < REGFILE; i++)
        h = (h ^ regfile[i]) * 1099511628211ULL;
    return h;
}

enum { EV_DEV_RD, EV_DEV_WR, EV_SYSRD, EV_SYSWR, EV_HELPER, EV_TIMER };
typedef struct ev { uint32_t kind, id; uint64_t a, b, h, t; } ev;   /* t: the clock's now */
#define MAX_EV 256
static ev       events[MAX_EV];
static unsigned n_ev;

/* What any C function may do to the host's vector registers, and few do: other values in every
 * one a call does not keep. Native V ops hold register file slots there. */
static void spoil_vectors(void)
{
#if defined(__x86_64__)
#define R(n) "pcmpeqd %%xmm" #n ", %%xmm" #n "\n\t"
    __asm__ volatile(R(0) R(1) R(2) R(3) R(4) R(5) R(6) R(7) R(8) R(9) R(10) R(11) R(12) R(13) R(14) R(15)
                     ::: "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9",
                     "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#undef R
#elif defined(__aarch64__)
#define R(n) "movi v" #n ".16b, #255\n\t"
    __asm__ volatile(R(0) R(1) R(2) R(3) R(4) R(5) R(6) R(7) R(16) R(17) R(18) R(19) R(20) R(21) R(22) R(23)
                     R(24) R(25) R(26) R(27) R(28) R(29) R(30) R(31)
                     ::: "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20",
                     "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#undef R
#endif
}

static void log_ev(uint32_t kind, uint32_t id, uint64_t a, uint64_t b)
{
    spoil_vectors();
    /* the time as a reader in the core sees it: a shadow brought up to the hart's cycles
     * first (native code leaves it behind, sched.h; uam_machine_time_sync) */
    if (cnode.cycles)
        uam_cycle_moved(&cnode);
    if (n_ev < MAX_EV)
        events[n_ev] = (ev){ kind, id, a, b, regfile_hash(), uam_sched_now(&sched) };
    n_ev++;
}

/* ---- the observer device ---------------------------------------------------- */

static uint64_t dev_counter;   /* part of the saved state */
static unsigned dev_accesses, dev_exit_at;

static void dev_access(void)
{
    if (++dev_accesses == dev_exit_at)
        uam_cpu_request_exit(&cpu);
    if (timed && !(dev_counter & 3)) {   /* the time part: a stall, as uam_device_stall makes */
        cpu.cycles += 1 + (dev_counter >> 2 & 7);
        uam_cycle_moved(&cnode);
    }
}
static uam_status dev_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)d;
    *v = (dev_counter++ * 0x9E3779B97F4A7C15ULL + off) & uam_mask(8 * size);
    log_ev(EV_DEV_RD, (uint32_t)off, size, *v);
    dev_access();
    return UAM_OK;
}
static uam_status dev_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)d;
    dev_counter += v;
    log_ev(EV_DEV_WR, (uint32_t)off, size, v);
    dev_access();
    return UAM_OK;
}
static const uam_device_ops dev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,observer", .flags = UAM_BRICK_STATELESS },
    .endian = UAM_ACC_LE, .read = dev_read, .write = dev_write,
};

/* ---- the test ISA: helpers and sysregs ------------------------------------- */

static uint64_t h_pure(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)c; (void)st;
    spoil_vectors();
    return a * 3 + b;
}
static uint64_t h_reads(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)b; (void)c; (void)st;
    log_ev(EV_HELPER, 1, a, 0);
    return regfile_hash() ^ a;
}
static uint64_t h_fault(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)b; (void)c;
    log_ev(EV_HELPER, 2, a, 0);
    if ((a & 3) == 3)
        *st = UAM_ERR_FAULT;
    return a + 1;
}
static uint64_t h_writes(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)c; (void)st;
    log_ev(EV_HELPER, 3, a, b);
    regfile[a % ADDR_SLOTS] = (uint8_t)b;
    return 0;
}
static const uam_helper_desc helper_desc[] = {
    { "pure",   2, { 32, 64, 0 }, 64, UAM_HELPER_PURE, h_pure, 0 },
    { "reads",  1, { 64, 0, 0 },  32, UAM_HELPER_READS_STATE, h_reads, 0 },
    { "fault",  1, { 32, 0, 0 },  16, UAM_HELPER_MAY_FAULT | UAM_HELPER_READS_STATE, h_fault, 0 },
    { "writes", 2, { 8, 64, 0 },  0,  UAM_HELPER_WRITES_STATE, h_writes, 0 },
};

static uam_status sys_rd(uam_cpu *c, uint32_t id, uint64_t *v)
{
    (void)c;
    log_ev(EV_SYSRD, id, 0, 0);
    if (id > 3)
        return UAM_ERR_INVALID;
    *v = regfile_hash() + id;
    return UAM_OK;
}
static uam_status sys_wr(uam_cpu *c, uint32_t id, uint64_t v)
{
    (void)c;
    log_ev(EV_SYSWR, id, v, 0);
    return id > 3 ? UAM_ERR_INVALID : UAM_OK;
}

static const uam_isa test_isa = {
    .name = "jitdiff", .addr_width = 64, .byte_order = UAM_ORDER_LITTLE, .regfile_size = REGFILE,
    .helpers = { helper_desc, UAM_ARRAY_LEN(helper_desc) },
    .sysreg_read = sys_rd, .sysreg_write = sys_wr,
};

/* ---- machine ------------------------------------------------------------------ */

static uam_bus     bus;
static uam_region *ram;
static uam_exec    ex;
static uam_device  dev;
static uint64_t    temps[4096];

static void setup(void)
{
    static uint8_t rom[ROM_SIZE];
    for (unsigned i = 0; i < ROM_SIZE; i++)
        rom[i] = (uint8_t)(i * 37 + 11);
    uam_bus_init(&bus);
    uam_device_init(&dev, &dev_ops, "observer");
    if (uam_bus_map_ram_ex(&bus, "ram", RAM_BASE, RAM_SIZE, NULL, &ram) != UAM_OK
        || uam_bus_map_rom(&bus, "rom", ROM_BASE, ROM_SIZE, rom, sizeof(rom)) != UAM_OK
        || uam_bus_map_mmio(&bus, "dev", DEV_BASE, DEV_SIZE, &dev) != UAM_OK) {
        fprintf(stderr, "test_jitdiff: cannot build the bus\n");
        exit(2);
    }
    cpu.regfile = regfile;
    cpu.regfile_size = REGFILE;
    cpu.bus = &bus;
    cpu.isa = &test_isa;
    uam_sched_init(&sched, &cpu.icount);
    if (uam_exec_init(&ex, &cpu, &sched) != UAM_OK || !uam_exec_set_jit(&ex, true)) {
        fprintf(stderr, "test_jitdiff: no JIT on this host\n");
        exit(0);
    }
}

/* Everything a run may change, and what it must agree on. */
typedef struct state {
    uint8_t          regfile[REGFILE];
    uint8_t          ram[RAM_SIZE];
    uint64_t         icount, deadline, dev_counter;
    uint64_t         now;          /* the clock's now (uam_sched_now): icount + idle */
    uint64_t         cycles;       /* the hart's cycles (the time part) */
    bool             exit_request;
    uam_reservation  resv;
    uint32_t         fp_acc, fp_last, fp_res;   /* the hart's float flag words (cpu->fp) */
} state;

typedef struct outcome {
    state            s;
    uam_block_result r;
    ev               ev[MAX_EV];
    unsigned         n_ev;
} outcome;

static state start;      /* the state every run of the current block starts from */
static bool  vops;       /* level V: blocks hold V ops (gen_vop) */
static bool  fops;       /* level F, TF: blocks hold F ops (gen_fop) */
static unsigned long f_ops, f_declined;   /* F ops generated; blocks the JIT declined there */
static bool  with_mem;   /* level A blocks touch no memory: skip RAM copies */

static void restore(const state *s)
{
    memcpy(regfile, s->regfile, REGFILE);
    if (with_mem)
        memcpy(ram->host, s->ram, RAM_SIZE);
    cpu.icount = s->icount;
    cpu.cycles = s->cycles;
    if (timed)   /* the timeline at the hart's cycles (sched.h) */
        uam_cycle_follow(&sched, &cnode);
    cpu.icount_deadline = s->deadline;
    cpu.exit_request = s->exit_request;
    cpu.resv = s->resv;
    cpu.fp.acc = s->fp_acc;
    cpu.fp.last = s->fp_last;
    cpu.fp.res = s->fp_res;
    dev_counter = s->dev_counter;
    dev_accesses = 0;
    n_ev = 0;
}

static void capture(state *s)
{
    memcpy(s->regfile, regfile, REGFILE);
    if (with_mem)
        memcpy(s->ram, ram->host, RAM_SIZE);
    s->icount = cpu.icount;
    s->now = uam_sched_now(&sched);
    s->cycles = cpu.cycles;
    s->deadline = cpu.icount_deadline;
    s->exit_request = cpu.exit_request;
    s->resv = cpu.resv;
    s->fp_acc = cpu.fp.acc;
    s->fp_last = cpu.fp.last;
    s->fp_res = cpu.fp.res;
    s->dev_counter = dev_counter;
}

enum { V_INTERP, V_INTERP_OPT, V_JIT, V_JIT_OPT, V_JIT_OPT_WARM, V__COUNT };
static const char *const vname[] = { "interp", "interp+opt", "jit", "jit+opt", "jit+opt warm" };

static void poison_temps(void)
{
    uint64_t p = rnd();
    for (unsigned i = 0; i < UAM_ARRAY_LEN(temps); i++)
        temps[i] = p + i * 0x9E3779B97F4A7C15ULL;
}

static void run_one(uam_block *blk, bool jit, bool cold, outcome *o)
{
    restore(&start);
    poison_temps();
    if (!jit) {
        o->r = timed ? uam_interp_block_cycles(&cpu, blk, &test_isa.helpers, temps)
                     : uam_interp_block(&cpu, blk, &test_isa.helpers, temps);
    } else {
        if (cold)
            uam_cpu_dtlb_flush(&cpu);
        uam_jit_chain ch = { .budget = 0, .link = false };
        if (timed)
            uam_jit_run_cycles(ex.jit, blk, temps, &ch, &o->r);
        else
            uam_jit_run(ex.jit, blk, temps, &ch, &o->r);
    }
    capture(&o->s);
    o->n_ev = n_ev;
    memcpy(o->ev, events, sizeof(ev) * (n_ev < MAX_EV ? n_ev : MAX_EV));
}

/* Compare the parts of a block result its kind defines. */
static bool same_result(const uam_block_result *a, const uam_block_result *b)
{
    if (a->kind != b->kind || a->pc != b->pc)
        return false;
    if (a->kind == UAM_BR_TRAP && a->trap_class != b->trap_class)
        return false;
    if (a->kind == UAM_BR_TRAP || a->kind == UAM_BR_FAULT)
        return a->exc.kind == b->exc.kind && a->exc.flags == b->exc.flags
            && a->exc.pc == b->exc.pc && a->exc.parent_pc == b->exc.parent_pc
            && a->exc.cause == b->exc.cause && a->exc.tval == b->exc.tval;
    return true;
}

static bool same_outcome(const outcome *a, const outcome *b, bool verbose)
{
    bool ok = true;
#define DIFF(cond, ...) do { if (cond) { ok = false; if (verbose) { fprintf(stderr, "    "); \
        fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)
    DIFF(!same_result(&a->r, &b->r),
         "result: kind %d pc 0x%llx exc %d/%llx/%llx cause %llx tval %llx  vs  kind %d pc 0x%llx exc %d/%llx/%llx cause %llx tval %llx",
         a->r.kind, (unsigned long long)a->r.pc, a->r.exc.kind,
         (unsigned long long)a->r.exc.pc, (unsigned long long)a->r.exc.parent_pc,
         (unsigned long long)a->r.exc.cause, (unsigned long long)a->r.exc.tval,
         b->r.kind, (unsigned long long)b->r.pc, b->r.exc.kind,
         (unsigned long long)b->r.exc.pc, (unsigned long long)b->r.exc.parent_pc,
         (unsigned long long)b->r.exc.cause, (unsigned long long)b->r.exc.tval);
    for (unsigned i = 0; i < REGFILE; i++)
        DIFF(a->s.regfile[i] != b->s.regfile[i], "regfile[%u]: 0x%02x vs 0x%02x", i,
             a->s.regfile[i], b->s.regfile[i]);
    if (with_mem)
        for (unsigned i = 0; i < RAM_SIZE; i++)
            DIFF(a->s.ram[i] != b->s.ram[i], "ram[0x%x]: 0x%02x vs 0x%02x", RAM_BASE + i,
                 a->s.ram[i], b->s.ram[i]);
    DIFF(a->s.icount != b->s.icount, "icount %llu vs %llu", (unsigned long long)a->s.icount,
         (unsigned long long)b->s.icount);
    DIFF(a->s.now != b->s.now, "clock now %llu vs %llu", (unsigned long long)a->s.now,
         (unsigned long long)b->s.now);
    DIFF(a->s.cycles != b->s.cycles, "cycles %llu vs %llu", (unsigned long long)a->s.cycles,
         (unsigned long long)b->s.cycles);
    DIFF(a->s.dev_counter != b->s.dev_counter, "device state differs");
    DIFF(a->s.exit_request != b->s.exit_request, "exit_request %d vs %d", a->s.exit_request,
         b->s.exit_request);
    DIFF(a->s.resv.valid != b->s.resv.valid
         || (a->s.resv.valid && (a->s.resv.addr != b->s.resv.addr || a->s.resv.size != b->s.resv.size)),
         "reservation differs");
    DIFF(a->s.fp_acc != b->s.fp_acc || a->s.fp_last != b->s.fp_last || a->s.fp_res != b->s.fp_res,
         "float flags acc %08x last %08x res %08x vs acc %08x last %08x res %08x", a->s.fp_acc,
         a->s.fp_last, a->s.fp_res, b->s.fp_acc, b->s.fp_last, b->s.fp_res);
    DIFF(a->n_ev != b->n_ev, "%u events vs %u", a->n_ev, b->n_ev);
    for (unsigned i = 0; i < a->n_ev && i < b->n_ev && i < MAX_EV; i++)
        DIFF(memcmp(&a->ev[i], &b->ev[i], sizeof(ev)) != 0,
             "event %u: kind %u id %u a 0x%llx b 0x%llx regs %016llx at %llu  vs  kind %u id %u a 0x%llx b 0x%llx regs %016llx at %llu",
             i, a->ev[i].kind, a->ev[i].id, (unsigned long long)a->ev[i].a,
             (unsigned long long)a->ev[i].b, (unsigned long long)a->ev[i].h,
             (unsigned long long)a->ev[i].t, b->ev[i].kind,
             b->ev[i].id, (unsigned long long)b->ev[i].a, (unsigned long long)b->ev[i].b,
             (unsigned long long)b->ev[i].h, (unsigned long long)b->ev[i].t);
#undef DIFF
    return ok;
}

static uam_block *clone_block(const uam_block *s)
{
    uam_block *d = malloc(sizeof(*d));
    *d = *s;
    d->backend = NULL;
    d->backend_free = NULL;
    d->insn = malloc(sizeof(uam_insn) * (s->n_insn ? s->n_insn : 1));
    d->temp_width = malloc(s->n_temp ? s->n_temp : 1);
    d->imm = malloc(sizeof(uint64_t) * (s->n_imm ? s->n_imm : 1));
    memcpy(d->insn, s->insn, sizeof(uam_insn) * s->n_insn);
    memcpy(d->temp_width, s->temp_width, s->n_temp);
    memcpy(d->imm, s->imm, sizeof(uint64_t) * s->n_imm);
    return d;
}

static bool verify_block(const uam_block *blk, char *err, size_t n)
{
    uam_verify_ctx vc = { .regfile_size = REGFILE, .helpers = &test_isa.helpers,
                          .profiles = UAM_PROFILE_F | UAM_PROFILE_V };
    return uam_verify(blk, &vc, err, n);
}

/* Run `raw` (a verified block) every way under the current start state. Returns the
 * first variant that disagrees with the reference, or 0. */
static int diff_block(const uam_block *raw, bool verbose)
{
    static outcome ref, got;
    uam_block *b0 = clone_block(raw), *b1 = clone_block(raw);
    int bad = 0;
    char err[256];
    if (!uam_optimize(b1) || !verify_block(b1, err, sizeof(err))) {
        fprintf(stderr, "test_jitdiff: optimizer produced an invalid block: %s\n", err);
        uam_print_block(stderr, b1, NULL);
        exit(1);
    }
    uam_jit_compile(ex.jit, b0);
    uam_jit_compile(ex.jit, b1);
    if (fops || vops)   /* level F, TF, V: neither kind of op makes the JIT decline a block */
        f_declined += (b0->backend == UAM_JIT_INTERP) + (b1->backend == UAM_JIT_INTERP);
    run_one(b0, false, false, &ref);
    for (int v = V_INTERP_OPT; v < V__COUNT && !bad; v++) {
        uam_block *blk = v == V_JIT ? b0 : b1;
        if (v >= V_JIT && blk->backend == UAM_JIT_INTERP)
            continue;   /* too large to compile: nothing to compare */
        if (v == V_JIT_OPT_WARM)
            run_one(blk, true, true, &got);   /* fills the data-TLB */
        run_one(blk, v >= V_JIT, v != V_JIT_OPT_WARM, &got);
        if (!same_outcome(&ref, &got, false)) {
            bad = v;
            if (verbose) {
                fprintf(stderr, "  %s disagrees with the interpreter:\n", vname[v]);
                same_outcome(&ref, &got, true);
            }
        }
    }
    uam_block_free(b0);
    uam_block_free(b1);
    return bad;
}

/* Greedily delete instructions while the block still verifies and still fails. */
static uam_block *shrink(uam_block *blk)
{
    char err[256];
    bool progress = true;
    while (progress) {
        progress = false;
        for (uint32_t i = blk->n_insn - 1; i >= 1 && i < blk->n_insn; i--) {
            uam_block *c = clone_block(blk);
            if (c->insn[i].op == UAM_OP_IMARK)
                c->n_guest--;
            memmove(&c->insn[i], &c->insn[i + 1], sizeof(uam_insn) * (c->n_insn - i - 1));
            c->n_insn--;
            if (verify_block(c, err, sizeof(err)) && diff_block(c, false)) {
                uam_block_free(blk);
                blk = c;
                progress = true;
            } else {
                uam_block_free(c);
            }
        }
    }
    return blk;
}

static void report(uam_block *raw, const char *what)
{
    failures++;
    fprintf(stderr, "FAIL %s\n", what);
    raw = shrink(raw);
    fprintf(stderr, "  shrunk block:\n");
    uam_print_block(stderr, raw, NULL);
    fprintf(stderr, "  start: icount %llu deadline %llu exit_request %d device exit at %u\n",
            (unsigned long long)start.icount, (unsigned long long)start.deadline,
            start.exit_request, dev_exit_at);
    if (timed)
        fprintf(stderr, "  cycles %llu, clock %llu/%llu of the root from (%llu, %llu)\n",
                (unsigned long long)start.cycles, (unsigned long long)cnode.node.num,
                (unsigned long long)cnode.node.den, (unsigned long long)cnode.node.t0,
                (unsigned long long)cnode.node.c0);
    diff_block(raw, true);
    uam_block_free(raw);
}

/* ---- level A: every pure op ---------------------------------------------------- */

static bool pure_op(uam_opcode op)
{
    const uam_opinfo *oi = &uam_opinfo_table[op];
    return op != UAM_OP_GET && op != UAM_OP_IMARK && oi->result != UAM_RK_NONE
        && !(oi->props & (UAM_P_EFFECT | UAM_P_GUARD | UAM_P_FAULT));
}

/* A temp holding the w-bit input stored at regfile[off]. */
static uam_ref input(uam_builder *b, unsigned w, uint32_t off)
{
    if (w == 1)
        return uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, off));
    return uam_get(b, w, off);
}

/* Block: inputs from regfile[0/8/16], op, result zero-extended into regfile[32].
 * `imm_mask` bit k: operand k is an immediate. Returns NULL if it does not verify. */
static uam_block *op_block(uam_builder *b, uam_opcode op, unsigned w, unsigned src_w,
                           unsigned imm_mask, const uint64_t v[3])
{
    const uam_opinfo *oi = &uam_opinfo_table[op];
    const bool conv = op == UAM_OP_ZEXT || op == UAM_OP_SEXT || op == UAM_OP_TRUNC;
    uam_builder_begin(b, 0x1000);
    uam_imark(b, 0x1000, 4);
    uam_ref src[3] = { NONE, NONE, NONE };
    for (unsigned k = 0; k < oi->n_src; k++) {
        unsigned ow = (k == 0 && conv) ? src_w : (k == 0 && op == UAM_OP_SELECT) ? 1 : w;
        src[k] = (imm_mask >> k) & 1 ? uam_imm(b, v[k] & uam_mask(ow)) : input(b, ow, 8 * k);
    }
    unsigned rw = oi->result == UAM_RK_BOOL ? 1 : w;
    uam_ref r = uam_emit(b, op, w, 0, 0, NONE, src[0], src[1], src[2], rw);
    if (rw < 64)
        r = uam_unop(b, UAM_OP_ZEXT, 64, r);
    uam_put(b, 64, 32, r, NONE);
    uam_exit(b, NONE, uam_imm(b, 0x1004), UAM_EXIT_JUMP);
    uam_block *blk = uam_builder_finish(b);
    char err[256];
    if (!verify_block(blk, err, sizeof(err))) {
        uam_block_free(blk);
        return NULL;
    }
    return blk;
}

static void level_a(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    with_mem = false;
    dev_exit_at = 0;
    unsigned n_blocks = 0;
    for (int op = 0; op < UAM_OP__COUNT; op++) {
        if (!pure_op((uam_opcode)op))
            continue;
        const uam_opinfo *oi = &uam_opinfo_table[op];
        const bool conv = op == UAM_OP_ZEXT || op == UAM_OP_SEXT || op == UAM_OP_TRUNC;
        for (unsigned wi = 0; wi < UAM_ARRAY_LEN(widths); wi++) {
            for (unsigned si = 0; si < (conv ? UAM_ARRAY_LEN(widths) : 1); si++) {
                const unsigned w = widths[wi], sw = conv ? widths[si] : w;
                for (unsigned form = 0; form < (1u << oi->n_src); form++) {
                    if (conv && (form & 1))
                        continue;   /* a conversion's source must be a temp */
                    for (unsigned it = 0; it < 160; it++) {
                        uint64_t v[3];
                        for (unsigned k = 0; k < 3; k++) {
                            unsigned ow = (k == 0 && conv) ? sw : (k == 0 && op == UAM_OP_SELECT) ? 1 : w;
                            v[k] = val(ow);
                        }
                        uam_block *blk = op_block(&b, (uam_opcode)op, w, sw, form, v);
                        if (!blk)
                            goto next_form;   /* this width / form is not valid IR */
                        memset(start.regfile, 0, REGFILE);
                        for (unsigned k = 0; k < 3; k++)
                            for (unsigned i = 0; i < 8; i++)
                                start.regfile[8 * k + i] = (uint8_t)(v[k] >> (8 * i));
                        start.icount = ICOUNT0;
                        start.deadline = UINT64_MAX;
                        start.exit_request = false;
                        checks++;
                        n_blocks++;
                        if (diff_block(blk, false)) {
                            char what[128];
                            snprintf(what, sizeof(what), "level A: %s.%u (src %u, imm mask %u)",
                                     oi->mnemonic, w, sw, form);
                            report(blk, what);
                            goto next_form;
                        }
                        uam_block_free(blk);
                    }
                next_form:;
                }
            }
        }
    }
    uam_builder_free(&b);
    printf("test_jitdiff: level A: %u op blocks\n", n_blocks);
}

/* ---- level C: shapes the optimizer rewrites ------------------------------------- */

/* Each pattern is built from registers 0..72 of a random register file and must
 * behave the same however the optimizer rewrites it. */
static void pattern(uam_builder *b, unsigned p)
{
    const uam_ref N = NONE;
    uam_builder_begin(b, 0x3000);
    uam_imark(b, 0x3000, 4);
    switch (p) {
    case 0: {   /* a used GET between a PUT and the PUT that overwrites it */
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        uam_ref t = uam_get(b, 8, 1);
        uam_put(b, 32, 0, uam_get(b, 32, 16), N);
        uam_put(b, 8, 40, t, N);
        break;
    }
    case 1: {   /* a guarded exit between two writes of a flag */
        uam_ref c = uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 64));
        uam_put(b, 8, 65, uam_unop(b, UAM_OP_ZEXT, 8, c), N);
        uam_exit(b, uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 66)), uam_imm(b, 0x3100), UAM_EXIT_JUMP);
        uam_put(b, 8, 65, uam_imm(b, 7), N);
        break;
    }
    case 2: {   /* the same conversion to two widths */
        uam_ref t = uam_get(b, 8, 1);
        uam_put(b, 16, 40, uam_unop(b, UAM_OP_SEXT, 16, t), N);
        uam_put(b, 32, 48, uam_unop(b, UAM_OP_SEXT, 32, t), N);
        uam_put(b, 32, 56, uam_unop(b, UAM_OP_ZEXT, 32, t), N);
        break;
    }
    case 3: {   /* a flag written, then read back the ways lifters do */
        uam_ref c = uam_binop(b, UAM_OP_ULT, 32, uam_get(b, 32, 0), uam_get(b, 32, 8));
        uam_put(b, 8, 64, uam_unop(b, UAM_OP_ZEXT, 8, c), N);
        uam_imark(b, 0x3004, 4);
        uam_ref f = uam_get(b, 8, 64);
        uam_ref ne = uam_binop(b, UAM_OP_NE, 8, f, uam_imm(b, 0));
        uam_ref eq = uam_binop(b, UAM_OP_EQ, 8, f, uam_imm(b, 0));
        uam_ref e1 = uam_binop(b, UAM_OP_EQ, 8, f, uam_imm(b, 1));
        uam_ref nn = uam_binop(b, UAM_OP_XOR, 1, ne, uam_imm(b, 1));
        uam_ref tr = uam_unop(b, UAM_OP_TRUNC, 1, f);
        uam_put(b, 32, 32, uam_select(b, 32, nn, uam_get(b, 32, 16), uam_get(b, 32, 24)), N);
        uam_put(b, 8, 68, uam_unop(b, UAM_OP_ZEXT, 8, eq), N);
        uam_put(b, 8, 69, uam_unop(b, UAM_OP_ZEXT, 8, e1), N);
        uam_put(b, 8, 70, uam_unop(b, UAM_OP_ZEXT, 8, uam_select(b, 1, tr, uam_imm(b, 0), uam_imm(b, 1))), N);
        uam_put(b, 8, 71, uam_unop(b, UAM_OP_ZEXT, 8, uam_binop(b, UAM_OP_XOR, 1, nn, uam_imm(b, 1))), N);
        break;
    }
    case 4: {   /* guarded and unguarded writes of one register */
        uam_ref g = uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 64));
        uam_put(b, 32, 0, uam_get(b, 32, 8), g);
        uam_put(b, 32, 0, uam_get(b, 32, 16), N);
        uam_put(b, 32, 4, uam_get(b, 32, 24), N);
        uam_put(b, 32, 4, uam_get(b, 32, 32), g);
        break;
    }
    case 5: {   /* a state-reading helper between two writes */
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        uam_ref h = uam_helper(b, &test_isa.helpers, 1, uam_get(b, 64, 16), N, N, N);
        uam_put(b, 32, 0, h, N);
        break;
    }
    case 6: {   /* overlapping widths */
        uam_put(b, 64, 0, uam_get(b, 64, 8), N);
        uam_put(b, 32, 0, uam_get(b, 32, 16), N);
        uam_put(b, 32, 24, uam_get(b, 32, 32), N);
        uam_put(b, 64, 24, uam_get(b, 64, 40), N);
        break;
    }
    case 8: {   /* compares read once, as a guard or select condition (fused into the
                 * host flags), across a continuation imark */
        static const uam_opcode cmp[] = { UAM_OP_EQ, UAM_OP_NE, UAM_OP_ULT, UAM_OP_ULE,
                                          UAM_OP_SLT, UAM_OP_SLE, UAM_OP_CARRY, UAM_OP_SBORROW };
        uam_ref c = uam_binop(b, cmp[rn(8)], 32, uam_get(b, 32, 0), uam_get(b, 32, 8));
        uam_imark_cont(b, 0x3004, 4);
        uam_put(b, 32, 16, uam_get(b, 32, 24), c);
        uam_ref d = uam_binop(b, cmp[rn(8)], 8, uam_get(b, 8, 1), uam_get(b, 8, 9));
        uam_put(b, 32, 32, uam_select(b, 32, d, uam_get(b, 32, 40), uam_imm(b, 0x1234)), N);
        uam_ref e = uam_binop(b, cmp[rn(8)], 16, uam_get(b, 16, 2), uam_imm(b, 0x8000));
        uam_imark_cont(b, 0x3008, 4);
        uam_exit(b, e, uam_imm(b, 0x3200), UAM_EXIT_JUMP);
        break;
    }
    case 9: {   /* narrow reads of a register written or read whole earlier */
        uam_put(b, 64, 0, uam_unop(b, UAM_OP_ZEXT, 64, uam_get(b, 32, 8)), N);
        uam_put(b, 32, 40, uam_get(b, 32, 0), N);                 /* the low half */
        uam_put(b, 8, 44, uam_get(b, 8, 0), N);
        uam_put(b, 64, 16, uam_imm(b, 0x8877665544332211ull), N);
        uam_put(b, 16, 46, uam_get(b, 16, 16), N);                 /* of a constant */
        uam_ref w = uam_get(b, 64, 56);
        uam_put(b, 32, 48, uam_binop(b, UAM_OP_ADD, 32, uam_get(b, 32, 56),
                                     uam_unop(b, UAM_OP_TRUNC, 32, w)), N);
        uam_imark(b, 0x3004, 4);
        uam_put(b, 64, 24, uam_get(b, 64, 8), N);                  /* then a narrower write */
        uam_put(b, 8, 24, uam_get(b, 8, 1), N);
        uam_put(b, 32, 52, uam_get(b, 32, 24), N);
        uam_put(b, 64, 32, uam_get(b, 64, 0), N);                  /* a higher offset */
        uam_put(b, 8, 64, uam_get(b, 8, 33), N);
        uam_put(b, 64, 8, uam_get(b, 64, 56), uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 66)));
        uam_put(b, 32, 68, uam_get(b, 32, 8), N);                  /* after a guarded write */
        uam_ref h = uam_helper(b, &test_isa.helpers, 1, uam_get(b, 64, 16), N, N, N);
        uam_put(b, 8, 65, uam_get(b, 8, 0), N);                    /* after a helper */
        uam_put(b, 32, 56, h, N);
        break;
    }
    default: {  /* commutative operands and repeated subexpressions */
        uam_ref x = uam_get(b, 32, 0), y = uam_get(b, 32, 8);
        uam_ref s1 = uam_binop(b, UAM_OP_ADD, 32, x, y), s2 = uam_binop(b, UAM_OP_ADD, 32, y, x);
        uam_ref c1 = uam_binop(b, UAM_OP_CARRY, 32, x, y), c2 = uam_binop(b, UAM_OP_CARRY, 32, y, x);
        uam_ref k1 = uam_binop(b, UAM_OP_AND, 32, uam_imm(b, 0xFF), x);
        uam_ref k2 = uam_binop(b, UAM_OP_AND, 32, x, uam_imm(b, 0xFF));
        uam_put(b, 32, 16, uam_binop(b, UAM_OP_XOR, 32, s1, s2), N);
        uam_put(b, 8, 20, uam_unop(b, UAM_OP_ZEXT, 8, uam_binop(b, UAM_OP_XOR, 1, c1, c2)), N);
        uam_put(b, 32, 24, uam_binop(b, UAM_OP_SUB, 32, k1, k2), N);
        uam_put(b, 32, 28, s2, N);
        break;
    }
    }
    uam_exit(b, NONE, uam_imm(b, 0x3008), UAM_EXIT_JUMP);
}

/* Pattern 9 after the optimizer: the narrow reads of a known wider value at the same
 * offset are gone (5: offsets 0, 16, 56), the others still read the register file
 * (offset 24 after a narrower write, 33, 8 after a guarded write, 0 after a helper). */
static void check_narrow_reads(const uam_block *raw)
{
    uam_block *o = clone_block(raw);
    unsigned narrow[REGFILE] = { 0 };
    if (uam_optimize(o))
        for (uint32_t i = 0; i < o->n_insn; i++)
            if (o->insn[i].op == UAM_OP_GET && o->insn[i].width < 64)
                narrow[o->insn[i].aux]++;
    checks++;
    if (narrow[16] || narrow[56] || narrow[0] != 1 || !narrow[24] || !narrow[33] || narrow[8] != 2) {
        fprintf(stderr, "FAIL level C: narrow reads not forwarded as expected "
                "(GETs at 0:%u 8:%u 16:%u 24:%u 33:%u 56:%u)\n", narrow[0], narrow[8],
                narrow[16], narrow[24], narrow[33], narrow[56]);
        uam_print_block(stderr, o, NULL);
        failures++;
    }
    uam_block_free(o);
}

static void level_c(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    with_mem = false;
    dev_exit_at = 0;
    unsigned n = 0;
    for (unsigned p = 0; p < 10; p++) {
        for (unsigned it = 0; it < 400; it++) {
            pattern(&b, p);
            uam_block *blk = uam_builder_finish(&b);
            char err[256];
            if (!verify_block(blk, err, sizeof(err))) {
                fprintf(stderr, "FAIL level C: pattern %u does not verify: %s\n", p, err);
                failures++;
                uam_block_free(blk);
                break;
            }
            if (p == 9 && it == 0)
                check_narrow_reads(blk);
            for (unsigned i = 0; i < ADDR_SLOTS; i++)
                start.regfile[i] = chance(40) ? (uint8_t)rn(2) : (uint8_t)val(8);
            start.icount = ICOUNT0;
            start.deadline = UINT64_MAX;
            start.exit_request = false;
            checks++;
            n++;
            if (diff_block(blk, false)) {
                char what[64];
                snprintf(what, sizeof(what), "level C: pattern %u", p);
                report(blk, what);
                break;
            }
            uam_block_free(blk);
        }
    }
    uam_builder_free(&b);
    printf("test_jitdiff: level C: %u pattern runs\n", n);
}

/* ---- level D: register writes deferred across instructions ----------------------- */

static void random_start(void);

/* A load whose address picks the path: RAM, ROM, the observer device (its events hash
 * the register file), a page-crossing RAM word, or the hole (a fault). */
static uam_ref d_load(uam_builder *b, unsigned which)
{
    static const uint64_t at[] = { RAM_BASE + 0x40, ROM_BASE + 0x80, DEV_BASE + 4,
                                   RAM_BASE + 0xFFE, HOLE };
    return uam_ld(b, 32, UAM_ACC_LE, uam_imm(b, at[which % 5]), NONE);
}

/* Flag-like bytes 64..69 from two operands, as an ALU instruction sets them. */
static void d_flags(uam_builder *b, uam_ref x, uam_ref y, uam_ref g)
{
    static const uam_opcode cmp[] = { UAM_OP_EQ, UAM_OP_ULT, UAM_OP_SLT, UAM_OP_CARRY,
                                      UAM_OP_SBORROW, UAM_OP_SLE };
    for (unsigned k = 0; k < 6; k++)
        uam_put(b, 8, 64 + k, uam_unop(b, UAM_OP_ZEXT, 8, uam_binop(b, cmp[k], 32, x, y)),
                k == 3 ? g : NONE);
}

/* Each pattern spans several instructions with a soft point (a stop check, a load's
 * slow path) between a write and the write that overwrites it. */
static void d_pattern(uam_builder *b, unsigned p)
{
    const uam_ref N = NONE;
    uint64_t pc = 0x4000;
    uam_builder_begin(b, pc);
    uam_imark(b, pc, 4);
#define NEXT() uam_imark(b, pc += 4, 4)
    switch (p) {
    case 0:   /* a write done in place that partly overlaps a pending one (overlap rule) */
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        NEXT();
        uam_put(b, 16, 0, uam_get(b, 16, 16), N);
        NEXT();
        uam_put(b, 32, 44, d_load(b, rn(5)), N);
        NEXT();
        uam_put(b, 16, 2, uam_get(b, 16, 24), N);
        break;
    case 1: { /* a guarded write done in place over a pending one */
        uam_ref g = uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 72));
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        NEXT();
        uam_put(b, 64, 0, uam_get(b, 64, 16), g);
        NEXT();
        uam_put(b, 32, 44, d_load(b, rn(5)), N);
        NEXT();
        uam_put(b, 32, 0, uam_get(b, 32, 24), N);
        break;
    }
    case 2:   /* pieces overwritten one at a time, replayed in order */
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        NEXT();
        uam_put(b, 16, 0, uam_get(b, 16, 16), N);
        NEXT();
        uam_put(b, 32, 44, d_load(b, rn(5)), N);
        uam_put(b, 16, 2, uam_get(b, 16, 24), N);
        NEXT();
        uam_put(b, 32, 48, d_load(b, rn(5)), N);
        uam_put(b, 16, 0, uam_get(b, 16, 32), N);
        break;
    case 3: { /* a read between a write and the one that overwrites it */
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        NEXT();
        uam_ref t = uam_get(b, 8, 1);
        NEXT();
        uam_put(b, 32, 44, d_load(b, rn(5)), N);
        uam_put(b, 32, 0, uam_get(b, 32, 16), N);
        uam_put(b, 8, 40, t, N);
        break;
    }
    case 4:   /* continuation imarks (no stop) and plain ones between the writes */
        uam_put(b, 32, 0, uam_get(b, 32, 8), N);
        uam_imark_cont(b, pc, 4);
        uam_put(b, 32, 0, uam_get(b, 32, 12), N);
        NEXT();
        uam_put(b, 32, 4, uam_get(b, 32, 16), N);
        uam_imark_cont(b, pc, 4);
        uam_put(b, 32, 44, d_load(b, rn(5)), N);
        uam_put(b, 32, 0, uam_get(b, 32, 20), N);
        uam_put(b, 32, 4, uam_get(b, 32, 24), N);
        break;
    case 5: { /* immediates of every width, guarded and not, with a store in between */
        uam_ref g = uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 72));
        uam_put(b, 64, 0, uam_imm(b, 0x8000000012345678ull), N);
        uam_put(b, 64, 8, uam_imm(b, 0xFFFFFFFFFFFFFF80ull), g);
        uam_put(b, 16, 16, uam_imm(b, 0xBEEF), N);
        uam_put(b, 8, 18, uam_imm(b, 0x5A), g);
        NEXT();
        uam_st(b, 32, UAM_ACC_LE, uam_imm(b, rn(2) ? DEV_BASE + 8 : RAM_BASE + 0x80),
               uam_get(b, 32, 24), N);
        uam_put(b, 64, 0, uam_get(b, 64, 32), N);
        uam_put(b, 64, 8, uam_get(b, 64, 40), N);
        uam_put(b, 32, 16, uam_get(b, 32, 48), N);
        break;
    }
    case 7: { /* values only replays need, computed with rcx/rdx (variable shift, divide,
               * high multiply, a wide immediate), recomputed on a slow path */
        uam_ref x = uam_get(b, 32, 0), y = uam_get(b, 32, 8);
        uam_ref u = uam_get(b, 64, 32), v = uam_get(b, 64, 40);
        uam_put(b, 32, 16, uam_binop(b, UAM_OP_LSHR, 32, x, y), N);
        uam_put(b, 32, 20, uam_binop(b, UAM_OP_UDIV, 32, x, y), N);
        uam_put(b, 64, 24, uam_binop(b, UAM_OP_MULHU, 64, u, v), N);
        uam_put(b, 8, 64, uam_unop(b, UAM_OP_ZEXT, 8,
                                   uam_binop(b, UAM_OP_ULT, 64, u, uam_imm(b, 0x123456789ull))), N);
        NEXT();
        uam_ref at = chance(50) ? uam_imm(b, rn(2) ? DEV_BASE + 4 : RAM_BASE + 0x40)
                                : uam_get(b, 32, ADDR_SLOTS + 8 * rn(8));
        if (chance(50))
            uam_put(b, 32, 44, uam_ld(b, 32, UAM_ACC_LE, at, N), N);
        else
            uam_st(b, 32, UAM_ACC_LE, at, uam_get(b, 32, 48), N);
        NEXT();
        uam_put(b, 32, 16, uam_get(b, 32, 52), N);
        uam_put(b, 32, 20, uam_get(b, 32, 56), N);
        uam_put(b, 64, 24, uam_get(b, 64, 8), N);
        uam_put(b, 8, 64, uam_get(b, 8, 60), N);
        break;
    }
    case 8:   /* only immediates pending at a stop check: a constant overwritten in the
               * delay slot of a branch (MIPS `li v0, 0x3d; beq ...; li v0, 0x40`) */
        uam_put(b, 32, 0, uam_imm(b, 0x3d), N);
        uam_put(b, 8, 4, uam_imm(b, rn(256)), N);
        NEXT();
        uam_ref c = uam_binop(b, UAM_OP_EQ, 32, uam_get(b, 32, 8), uam_imm(b, 0x3d));
        uam_imark_cont(b, pc, 4);
        uam_put(b, 32, 0, uam_imm(b, 0x40), N);
        uam_put(b, 8, 4, uam_get(b, 8, 12), N);
        uam_exit(b, c, uam_imm(b, 0x4100), UAM_EXIT_JUMP);
        break;
    default: { /* flag-setting instructions, each with a memory access first */
        uam_ref g = uam_unop(b, UAM_OP_TRUNC, 1, uam_get(b, 8, 72));
        uam_ref x = uam_get(b, 32, 0), y = uam_get(b, 32, 8);
        uam_ref s = uam_binop(b, UAM_OP_ADD, 32, x, y);
        uam_put(b, 32, 0, s, N);
        d_flags(b, x, y, g);
        for (unsigned k = 0; k < 4; k++) {
            NEXT();
            uam_ref v = d_load(b, rn(8));   /* mostly RAM and ROM */
            uam_ref r = uam_binop(b, UAM_OP_SUB, 32, s, v);
            uam_put(b, 32, 0, r, N);
            d_flags(b, s, v, chance(50) ? g : N);
            s = r;
        }
        NEXT();
        d_flags(b, s, uam_get(b, 32, 16), N);
        break;
    }
    }
#undef NEXT
    uam_exit(b, NONE, uam_imm(b, pc + 4), UAM_EXIT_JUMP);
}

static void level_d(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    with_mem = true;
    unsigned n = 0;
    for (unsigned p = 0; p < 9 && failures < 5; p++) {
        for (unsigned it = 0; it < 150; it++) {
            d_pattern(&b, p);
            uam_block *blk = uam_builder_finish(&b);
            char err[256];
            if (!verify_block(blk, err, sizeof(err))) {
                fprintf(stderr, "FAIL level D: pattern %u does not verify: %s\n", p, err);
                failures++;
                uam_block_free(blk);
                break;
            }
            random_start();
            bool bad = false;
            /* stop conditions as in level B */
            for (unsigned s = 0; s < blk->n_guest + 5 && !bad; s++) {
                start.deadline = UINT64_MAX;
                start.exit_request = false;
                dev_exit_at = 0;
                if (s >= 1 && s <= blk->n_guest + 1)
                    start.deadline = ICOUNT0 + s - 1;
                else if (s == blk->n_guest + 2)
                    start.exit_request = true;
                else if (s >= blk->n_guest + 3)
                    dev_exit_at = s - blk->n_guest - 2;
                checks++;
                n++;
                if (diff_block(blk, false)) {
                    char what[64];
                    snprintf(what, sizeof(what), "level D: pattern %u (stop case %u)", p, s);
                    report(blk, what);
                    bad = true;
                }
            }
            if (bad)
                break;
            uam_block_free(blk);
        }
    }
    dev_exit_at = 0;
    uam_builder_free(&b);
    printf("test_jitdiff: level D: %u pattern runs\n", n);
}

/* ---- level B: random blocks ------------------------------------------------------ */

typedef struct gen {
    uam_builder *b;
    unsigned     aw;
    uam_ref      t[5][48];
    unsigned     nt[5];
    bool         put_seen;   /* the current instruction has written a register */
    uint64_t     pc;
    uam_ref      env[8];     /* level F: computed environments, to be shared */
    unsigned     nenv;
} gen;

static unsigned widx(unsigned w) { return w == 1 ? 0 : w == 8 ? 1 : w == 16 ? 2 : w == 32 ? 3 : 4; }

static void add_temp(gen *g, unsigned w, uam_ref r)
{
    unsigned k = widx(w);
    if (g->nt[k] < 48)
        g->t[k][g->nt[k]++] = r;
    else
        g->t[k][rn(48)] = r;
}

static uam_ref new_value(gen *g, unsigned w);

/* A register offset for a w-bit access: often one of a few hot ones (so writes and
 * reads of the same register meet: forwarding, overwritten PUTs), else anywhere. */
static uint32_t reg_off(unsigned w)
{
    static const uint32_t hot[] = { 0, 8, 16, 24, 64, 65, 66, 67, 68, 72 };
    if (chance(50)) {
        uint32_t o = hot[rn(UAM_ARRAY_LEN(hot))];
        if (o + w / 8 <= ADDR_SLOTS)
            return o;
    }
    return rn(ADDR_SLOTS - w / 8 + 1);
}

/* An operand of width w: an immediate, an existing temp, or a new one. */
static uam_ref operand(gen *g, unsigned w)
{
    unsigned k = widx(w);
    if (chance(25))
        return uam_imm(g->b, val(w));
    if (g->nt[k] && chance(85))
        return g->t[k][rn(g->nt[k])];
    return new_value(g, w);
}

static uam_ref temp_of(gen *g, unsigned w)
{
    unsigned k = widx(w);
    if (g->nt[k] && chance(85))
        return g->t[k][rn(g->nt[k])];
    return new_value(g, w);
}

static uam_ref new_value(gen *g, unsigned w)
{
    uam_ref r;
    if (w == 1) {
        static const uam_opcode cmp[] = { UAM_OP_EQ, UAM_OP_NE, UAM_OP_ULT, UAM_OP_ULE,
                                          UAM_OP_SLT, UAM_OP_SLE, UAM_OP_CARRY, UAM_OP_SBORROW };
        unsigned cw = widths[1 + rn(4)];
        const uam_ref y = operand(g, cw), x = temp_of(g, cw);
        r = uam_binop(g->b, cmp[rn(UAM_ARRAY_LEN(cmp))], cw, x, y);
    } else {
        r = uam_get(g->b, w, reg_off(w));
    }
    add_temp(g, w, r);
    return r;
}

static void gen_pure(gen *g)
{
    static const uam_opcode bin8[] = {
        UAM_OP_ADD, UAM_OP_SUB, UAM_OP_MUL, UAM_OP_MULHU, UAM_OP_MULHS, UAM_OP_UDIV, UAM_OP_SDIV,
        UAM_OP_UREM, UAM_OP_SREM, UAM_OP_SHL, UAM_OP_LSHR, UAM_OP_ASHR, UAM_OP_ROTR,
        UAM_OP_ULT, UAM_OP_ULE, UAM_OP_SLT, UAM_OP_SLE, UAM_OP_CARRY, UAM_OP_SCARRY, UAM_OP_SBORROW,
        UAM_OP_AND, UAM_OP_OR, UAM_OP_XOR, UAM_OP_EQ, UAM_OP_NE,
        UAM_OP_ADD, UAM_OP_SUB, UAM_OP_AND, UAM_OP_XOR, UAM_OP_SHL, UAM_OP_LSHR,
    };
    unsigned kind = rn(10);
    if (kind < 6) {                                   /* binary */
        uam_opcode op = bin8[rn(UAM_ARRAY_LEN(bin8))];
        bool logic = op == UAM_OP_AND || op == UAM_OP_OR || op == UAM_OP_XOR
                  || op == UAM_OP_EQ || op == UAM_OP_NE;
        unsigned w = logic && chance(20) ? 1 : widths[1 + rn(4)];
        uam_ref a = operand(g, w);
        uam_ref bb = (op == UAM_OP_SHL || op == UAM_OP_LSHR || op == UAM_OP_ASHR || op == UAM_OP_ROTR)
                     && chance(50) ? uam_imm(g->b, rn(w + 3) & uam_mask(w)) : operand(g, w);
        bool boolres = uam_opinfo_table[op].result == UAM_RK_BOOL;
        add_temp(g, boolres ? 1 : w, uam_binop(g->b, op, w, a, bb));
    } else if (kind < 7) {                            /* unary bit op */
        static const uam_opcode un[] = { UAM_OP_CLZ, UAM_OP_CTZ, UAM_OP_POPCNT, UAM_OP_BSWAP };
        uam_opcode op = un[rn(4)];
        unsigned w = widths[(op == UAM_OP_BSWAP ? 2 : 1) + rn(op == UAM_OP_BSWAP ? 3 : 4)];
        add_temp(g, w, uam_unop(g->b, op, w, operand(g, w)));
    } else if (kind < 9) {                            /* conversion */
        unsigned a = rn(5), c = rn(5);
        if (a == c)
            return;
        unsigned sw = widths[a], w = widths[c];
        uam_opcode op = sw > w ? UAM_OP_TRUNC : chance(50) ? UAM_OP_ZEXT : UAM_OP_SEXT;
        add_temp(g, w, uam_unop(g->b, op, w, temp_of(g, sw)));
    } else {                                          /* select */
        unsigned w = widths[rn(5)];
        const uam_ref f = operand(g, w), t = operand(g, w), c = operand(g, 1);
        add_temp(g, w, uam_select(g->b, w, c, t, f));
    }
}

/* A guard: none most of the time, else a 1-bit temp (sometimes a constant). */
static uam_ref guard(gen *g, unsigned pct)
{
    if (!chance(pct))
        return NONE;
    if (chance(10))
        return uam_imm(g->b, rn(2));
    return temp_of(g, 1);
}

/* An address for a `size`-byte access: RAM (aligned, unaligned, crossing a page),
 * ROM, the device, or a hole; constant or computed from an address slot. */
static uam_ref address(gen *g, unsigned size)
{
    uint64_t a;
    switch (rn(10)) {
    case 0: case 1: case 2: a = RAM_BASE + (uint64_t)rn(RAM_SIZE / size) * size; break;
    case 3: a = RAM_BASE + rn(RAM_SIZE - 8); break;
    case 4: {   /* the last one leaves RAM */
        const uint64_t page = 1 + rn(4), back = rn(7);
        a = RAM_BASE + 0x1000u * page - 1 - back;
        break;
    }
    case 5: a = ROM_BASE + rn(ROM_SIZE - 8); break;
    case 6: case 7: a = DEV_BASE + (uint64_t)rn(64) * size; break;
    case 8: a = HOLE + rn(0x100); break;
    default:
        a = g->aw == 64 && chance(50) ? 0x123400000000ULL + rn(64) : RAM_BASE + rn(RAM_SIZE - 8);
        break;
    }
    if (chance(50))
        return uam_imm(g->b, a & uam_mask(g->aw));
    /* computed: a slot holding a base address, plus an offset */
    unsigned slot = rn(8);
    uam_ref base = uam_get(g->b, g->aw, ADDR_SLOTS + 8 * slot);
    if (chance(50))
        return base;
    return uam_binop(g->b, UAM_OP_ADD, g->aw, base, uam_imm(g->b, rn(16)));
}

static unsigned acc_flags(void)
{
    unsigned f = chance(50) ? UAM_ACC_LE : UAM_ACC_BE;
    if (chance(20))
        f |= UAM_ACC_ALIGNED;
    return f;
}

/* One op that may fault (only before the instruction's first PUT). */
static void gen_faulting(gen *g)
{
    unsigned w = widths[1 + rn(4)], size = w / 8;
    switch (rn(12)) {
    case 0: case 1: case 2: case 3: {
        const uam_ref gd = guard(g, 20), at = address(g, size);
        add_temp(g, w, uam_ld(g->b, w, acc_flags(), at, gd));
        break;
    }
    case 4: case 5: case 6: {
        const uam_ref gd = guard(g, 20), v = operand(g, w), at = address(g, size);
        uam_st(g->b, w, acc_flags(), at, v, gd);
        break;
    }
    case 7:   /* exclusive pair pieces */
        if (chance(50)) {
            const uam_ref at = address(g, size);
            add_temp(g, w, uam_ld(g->b, w, acc_flags() | UAM_ACC_X, at, NONE));
        } else {
            const uam_ref v = operand(g, w), at = address(g, size);
            add_temp(g, 1, uam_stx(g->b, w, acc_flags(), at, v, NONE));
        }
        break;
    case 8:
        if (chance(50)) {
            const uam_ref gd = guard(g, 20), v = operand(g, w), at = address(g, size);
            const uam_amo_op aop = (uam_amo_op)rn(UAM_AMO__COUNT);
            add_temp(g, w, uam_amo(g->b, w, acc_flags(), aop, at, v, gd));
        } else {
            const uam_ref gd = guard(g, 20), nv = operand(g, w), ov = operand(g, w);
            const uam_ref at = address(g, size);
            add_temp(g, w, uam_cas(g->b, w, acc_flags(), at, ov, nv, gd));
        }
        break;
    case 9: {
        const uam_ref gd = guard(g, 20);
        add_temp(g, w, uam_sysrd(g->b, w, chance(85) ? rn(4) : 7, gd));
        break;
    }
    case 10: {
        const uam_ref gd = guard(g, 20), v = operand(g, w);
        uam_syswr(g->b, w, chance(85) ? rn(4) : 7, v, gd);
        break;
    }
    default: {
        const uam_ref gd = guard(g, 20);
        uam_ref r = uam_helper(g->b, &test_isa.helpers, 2, operand(g, 32), NONE, NONE, gd);
        add_temp(g, 16, r);
        if (chance(15)) {
            const uam_ref y = operand(g, g->aw), x = operand(g, g->aw);
            const uam_trap_class tc = (uam_trap_class)rn(3);
            uam_trap(g->b, temp_of(g, 1), tc, x, y);
        }
        break;
    }
    }
}

static uam_ref exit_target(gen *g)
{
    if (chance(70))
        return uam_imm(g->b, (g->pc + 4 * rn(8)) & uam_mask(g->aw));
    return uam_get(g->b, g->aw, ADDR_SLOTS + 8 * rn(8));
}

static void gen_fop(gen *g);

/* A V op: any operation, width, immediate, on any slots (the result not in an address
 * slot), its summary kept as a value or not asked for. */
static void gen_vop(gen *g)
{
    uam_vop_op op;
    unsigned w, imm;
    do {
        op = (uam_vop_op)rn(UAM_V__COUNT);
        w = widths[1 + rn(4)];
    } while (!(uam_vopinfo_table[op].widths & w / 8));
    do
        imm = chance(50) ? 0 : rn(64);
    while (!uam_vop_imm_ok(op, w, imm));
    const uam_vopinfo *vi = &uam_vopinfo_table[op];
    uint32_t s[4] = { 0 };
    for (unsigned k = 0; k <= vi->n_src; k++)
        s[k] = 16 * (chance(70) ? rn(2) + 4 * rn(2) : rn(k ? REGFILE / 16 : ADDR_SLOTS / 16));
    const uam_ref sum = uam_vop(g->b, op, w, imm, s[0], s[1], s[2], s[3], vi->summary && chance(60));
    if (!uam_ref_is_none(sum))
        add_temp(g, 32, sum);
    g->put_seen = true;
}

/* One op that cannot fault. */
static void gen_safe(gen *g)
{
    if (fops && chance(30)) {
        gen_fop(g);
        return;
    }
    if (vops && chance(45)) {
        gen_vop(g);
        return;
    }
    unsigned r = rn(20);
    if (r < 9) {
        gen_pure(g);
    } else if (r < 11) {
        new_value(g, widths[1 + rn(4)]);
    } else if (r < 14) {
        unsigned w = widths[1 + rn(4)];
        const uam_ref gd = guard(g, 25), v = operand(g, w);
        uam_put(g->b, w, reg_off(w), v, gd);
        g->put_seen = true;
    } else if (r < 15) {   /* a flag byte written as a zero-extended boolean */
        const uam_ref gd = guard(g, 10);
        const uam_ref v = uam_unop(g->b, UAM_OP_ZEXT, 8, temp_of(g, 1));
        uam_put(g->b, 8, 64 + rn(4), v, gd);
        g->put_seen = true;
    } else if (r < 16) {   /* a flag byte read back as a boolean, the ways lifters do */
        uam_ref f = uam_get(g->b, 8, 64 + rn(4));
        static const uam_opcode cmp[] = { UAM_OP_NE, UAM_OP_EQ };
        uam_ref v;
        if (rn(3) == 0) {
            v = uam_unop(g->b, UAM_OP_TRUNC, 1, f);
        } else {
            const uam_ref k = uam_imm(g->b, rn(2));
            v = uam_binop(g->b, cmp[rn(2)], 8, f, k);
        }
        if (chance(30))
            v = uam_binop(g->b, UAM_OP_XOR, 1, v, uam_imm(g->b, 1));
        add_temp(g, 1, v);
    } else if (r < 17) {
        const uam_ref to = exit_target(g);
        uam_exit(g->b, temp_of(g, 1), to, UAM_EXIT_JUMP);
    } else if (r < 18) {
        const uam_ref y = operand(g, 64), x = operand(g, 32);
        add_temp(g, 64, uam_helper(g->b, &test_isa.helpers, 0, x, y, NONE, NONE));
    } else if (r < 19) {
        const uam_ref gd = guard(g, 20);
        add_temp(g, 32, uam_helper(g->b, &test_isa.helpers, 1, operand(g, 64), NONE, NONE, gd));
    } else {
        const uam_ref gd = guard(g, 20), y = operand(g, 64), x = operand(g, 8);
        uam_helper(g->b, &test_isa.helpers, 3, x, y, NONE, gd);
    }
}

/* The time part: a dynamic cost, a small constant or a computed one, maybe guarded (the
 * builder charges costs: b->costs); with big_costs, now and then a constant past 2^12,
 * 2^24, 2^31 or 2^32. */
static bool big_costs;
static void gen_cost(gen *g)
{
    /* one call a statement: the draws in a fixed order on every host */
    const unsigned w = widths[1 + rn(4)];
    uam_ref a;
    if (big_costs && chance(8)) {
        static const uint64_t past[4] = { 1u << 12, 1u << 24, 1u << 31, UINT64_C(1) << 32 };
        const unsigned k = rn(4);
        const uint64_t c = past[k] + rn(k ? 1000 : 1u << 20);
        a = uam_imm(g->b, c);
    } else if (chance(40)) {
        a = uam_imm(g->b, rn(9));
    } else {
        const uam_ref x = operand(g, w);
        const uam_ref m = uam_imm(g->b, rn(2) ? 15 : 3);
        a = uam_binop(g->b, UAM_OP_AND, w, x, m);
    }
    const uam_ref gd = guard(g, 40);
    uam_cost_dyn(g->b, a, gd);
}

/* Level F: float edge values of format w (zeros, infinities, NaNs quiet and signalling,
 * the smallest subnormal and normal, the largest finite, one), or level B's operands. */
static uam_ref f_operand(gen *g, unsigned w)
{
    static const uint64_t edge[2][10] = {
        { 0, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u, 1, 0x00800000u,
          0x7F7FFFFFu, 0x3F800000u },
        { 0, UINT64_C(0x8000000000000000), UINT64_C(0x7FF0000000000000),
          UINT64_C(0xFFF0000000000000), UINT64_C(0x7FF8000000000000),
          UINT64_C(0x7FF0000000000001), 1, UINT64_C(0x0010000000000000),
          UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x3FF0000000000000) },
    };
    if (chance(25))
        return uam_imm(g->b, edge[w == 64][rn(10)]);
    return operand(g, w);
}

/* An environment (UAM_F_ENV): an immediate, with junk in its ignored bits now and then; one
 * computed from the register file with base ops as a lifter computes it (valid fields:
 * rounding mode 0..3, either flush rule, daz, wrap); one computed before; or none, where
 * the op may have none. */
static uam_ref f_env(gen *g, bool may_none)
{
    const unsigned r = rn(10);
    if (may_none && r < 2)
        return NONE;
    if (r < 5) {
        const unsigned rm = rn(5), ftz = rn(3), daz = rn(2), wrap = rn(4);
        const uint32_t junk = chance(30) ? (uint32_t)rnd() & 0xFFFFFF00u : 0;
        return uam_imm(g->b, UAM_F_ENV(rm, ftz, daz, wrap) | junk);
    }
    if (g->nenv && chance(50))
        return g->env[rn(g->nenv)];
    const uam_ref x = temp_of(g, 32);
    const uam_ref m = uam_imm(g->b, chance(50) ? 0xFF00F3u : 0xFF00EBu);
    const uam_ref e = uam_binop(g->b, UAM_OP_AND, 32, x, m);
    g->env[g->nenv < 8 ? g->nenv++ : rn(8)] = e;
    return e;
}

/* The environment of an op shaped for the x86-64 JIT's native path: env 0 as an immediate
 * (with junk in its ignored bits by turns), or computed from the register file with its low
 * byte cleared, shared between ops. */
static uam_ref f_env0(gen *g)
{
    const unsigned r = rn(4);
    if (r == 0)
        return uam_imm(g->b, chance(50) ? 0 : (uint32_t)rnd() & 0xFFFFFF00u);
    if (r == 1 && g->nenv)
        return g->env[rn(g->nenv)];
    const uam_ref e = uam_binop(g->b, UAM_OP_AND, 32, temp_of(g, 32), uam_imm(g->b, 0xFF00FF00u));
    g->env[g->nenv < 8 ? g->nenv++ : rn(8)] = e;
    return e;
}

/* aux of an op shaped for the native path: no report, and no RF32 on an arithmetic op */
static uint32_t f_aux0(uam_opcode op, uint32_t aux)
{
    aux &= ~(UAM_F_REPORT | UAM_F_REPORT_OR | UAM_F_RCLASS | UAM_F_RCMP);
    if (op != UAM_OP_FCVT)
        aux &= ~(UAM_F_RF32 | UAM_F_WIDEN);
    return aux;
}

/* One F op (docs/uam-isa.md section 7.8) with random aux bits, operands and environment;
 * its result joins the temps. Like every generator here it draws in an order C fixes (one
 * draw a full expression, or draws sequenced by ?:, && and declarators), so the blocks
 * do not depend on the compiler's order of evaluation. About a third are shaped for the
 * x86-64 JIT's native path (no report, env 0 or one whose low byte is clear: f_aux0,
 * f_env0), which takes those its rules allow. */
static void gen_fop(gen *g)
{
    static const uam_opcode ops[] = {
        UAM_OP_FADD, UAM_OP_FSUB, UAM_OP_FMUL, UAM_OP_FDIV, UAM_OP_FSQRT, UAM_OP_FMA,
        UAM_OP_FCVT, UAM_OP_FTOI, UAM_OP_FFROMI, UAM_OP_FCMP, UAM_OP_FCLASS,
    };
    const uam_opcode op = ops[rn(UAM_ARRAY_LEN(ops))];
    const unsigned w = chance(50) ? 32 : 64;
    const unsigned rk = rn(20);   /* a report replacing or ORed into last, or none */
    const bool plain = chance(35);   /* shaped for the native path */
    uint32_t aux = rk < 6 ? UAM_F_REPORT : rk < 9 ? UAM_F_REPORT_OR : 0;
    uam_ref a = NONE, bb = NONE, c = NONE, env = NONE, r;
    switch (op) {
    case UAM_OP_FCLASS:
        aux = 0;
        a = f_operand(g, w);
        r = uam_fop(g->b, op, w, aux, a, NONE, NONE);
        break;
    case UAM_OP_FCVT:
        a = f_operand(g, w);
        if (w == 32 && chance(25)) {
            aux = UAM_F_EXACT;
        } else {
            if (chance(30)) aux |= UAM_F_RCLASS;
            if (w == 64 && chance(30)) aux |= UAM_F_WIDEN;
            env = plain ? f_env0(g) : f_env(g, false);
        }
        if (plain) aux = f_aux0(op, aux);
        r = uam_fop(g->b, op, w, aux, a, NONE, env);
        break;
    case UAM_OP_FTOI: {
        if (chance(50)) aux |= UAM_F_SIGNED;
        if (chance(40)) aux |= UAM_F_TRUNC;
        if (chance(50)) aux |= UAM_F_I64;
        if (chance(20)) aux |= UAM_F_SCALE((int)rn(9) - 4);
        a = f_operand(g, w);
        if (chance(30)) {
            aux |= UAM_F_INVCONST;
            bb = operand(g, (aux & UAM_F_I64) ? 64 : 32);
        }
        env = plain ? f_env0(g) : f_env(g, false);
        if (plain) aux = f_aux0(op, aux);
        r = uam_fop(g->b, op, w, aux, a, bb, env);
        break;
    }
    case UAM_OP_FFROMI:
        if (chance(50)) aux |= UAM_F_SIGNED;
        if (chance(50)) aux |= UAM_F_I64;
        if (chance(20)) aux |= UAM_F_SCALE((int)rn(9) - 4);
        if (chance(20)) aux |= UAM_F_RCLASS;
        a = operand(g, (aux & UAM_F_I64) ? 64 : 32);
        env = plain ? f_env0(g) : f_env(g, false);
        if (plain) aux = f_aux0(op, aux);
        r = uam_fop(g->b, op, w, aux, a, NONE, env);
        break;
    case UAM_OP_FCMP:
        if (chance(50)) aux |= UAM_F_SIGNALLING;
        if (chance(30)) aux |= UAM_F_RCMP;
        a = f_operand(g, w);
        bb = f_operand(g, w);
        env = plain ? f_env0(g) : f_env(g, true);
        if (plain) aux = f_aux0(op, aux);
        r = uam_fop(g->b, op, w, aux, a, bb, env);
        break;
    default:   /* FADD .. FDIV, FSQRT, FMA */
        if (w == 64 && chance(30)) aux |= UAM_F_RF32;
        if ((aux & UAM_F_RF32) && chance(40)) aux |= UAM_F_WIDEN;
        if (chance(30)) aux |= UAM_F_RCLASS;
        if (op == UAM_OP_FMA) aux |= UAM_F_FMA(rn(16));
        a = f_operand(g, w);
        if (op != UAM_OP_FSQRT)
            bb = f_operand(g, w);
        if (op == UAM_OP_FMA)
            c = f_operand(g, w);
        env = plain ? f_env0(g) : f_env(g, false);
        if (plain) aux = f_aux0(op, aux);
        r = op == UAM_OP_FMA ? uam_fma(g->b, w, aux, a, bb, c, env)
                             : uam_fop(g->b, op, w, aux, a, bb, env);
        break;
    }
    add_temp(g, uam_fop_dst_width(op, w, aux), r);
    f_ops++;
}

static uam_block *gen_block(uam_builder *b, unsigned aw)
{
    gen g = { .b = b, .aw = aw, .pc = 0x2000 };
    uam_builder_begin(b, g.pc);
    unsigned n_guest = 1 + rn(6);
    for (unsigned k = 0; k < n_guest; k++) {
        if (k > 0 && chance(15))
            uam_imark_cont(b, g.pc, 4);
        else
            uam_imark(b, g.pc, 4);
        if (k > 0 && chance(3))
            b->insn[b->n_insn - 1].flags |= UAM_IMARK_BREAK;
        g.put_seen = false;
        unsigned n1 = rn(4), n2 = 1 + rn(7);
        for (unsigned i = 0; i < n1; i++)
            gen_faulting(&g);
        for (unsigned i = 0; i < n2; i++) {
            if (timed && chance(20))
                gen_cost(&g);
            gen_safe(&g);
        }
        g.pc += 4;
    }
    unsigned t = rn(10);
    if (t < 8)
        uam_exit(b, NONE, exit_target(&g), UAM_EXIT_JUMP);
    else if (t < 9 && !g.put_seen) {   /* a trap may fault: not after a register write */
        const uam_ref y = operand(&g, aw), x = operand(&g, aw);
        uam_trap(b, NONE, (uam_trap_class)rn(3), x, y);
    } else
        uam_wait(b, uam_imm(b, g.pc & uam_mask(aw)));
    return uam_builder_finish(b);
}

static void random_start(void)
{
    for (unsigned i = 0; i < ADDR_SLOTS; i++)
        start.regfile[i] = chance(30) ? (uint8_t)rn(2) : (uint8_t)rnd();
    const uint64_t last = rn(7), any = rn(RAM_SIZE - 16);
    const uint64_t slot[8] = { RAM_BASE + 0x100, RAM_BASE + 0xFFD, ROM_BASE + 0x10, DEV_BASE,
                               HOLE, RAM_BASE + 0x2FFE, RAM_BASE + RAM_SIZE - 1 - last,
                               RAM_BASE + any };
    for (unsigned s = 0; s < 8; s++)
        for (unsigned i = 0; i < 8; i++)
            start.regfile[ADDR_SLOTS + 8 * s + i] = (uint8_t)(slot[s] >> (8 * i));
    for (unsigned i = 0; i < RAM_SIZE; i++)
        start.ram[i] = (uint8_t)rnd();
    start.icount = ICOUNT0;
    start.dev_counter = rnd();
    start.resv = (uam_reservation){ 0 };
    if (chance(30)) {
        start.resv.valid = true;
        start.resv.addr = RAM_BASE + 0x100;
        start.resv.size = 4;
    }
}

/* Level F (fops): the rule set a block runs under and what the hart's flag words hold
 * before it, drawn after the block and its start state. */
static void f_start(void)
{
    static const uam_fp_arch *const archs[5] = { &uam_fp_sse, &uam_fp_mips, &uam_fp_ppc,
                                                 &uam_fp_xtensa, &uam_fp_x87 };
    cpu.fp.arch = archs[rn(5)];
    start.fp_acc = chance(50) ? (uint32_t)rnd() & 0xFFu : 0;
    start.fp_last = chance(50) ? (uint32_t)rnd() & 0xFFu : 0;
    start.fp_res = chance(50) ? (uint32_t)rnd() & 0x7FFu : 0;
}

/* After level F, TF: every block compiled (checked); no F ops, a hart of no rule set,
 * flag words of 0. */
static void f_end(const char *lv)
{
    checks++;
    if (f_declined) {
        failures++;
        fprintf(stderr, "FAIL level %s: the JIT declined %lu blocks holding F ops\n", lv, f_declined);
    }
    printf("test_jitdiff: %slevel %s: %lu F ops, every block compiled natively\n",
           timed ? "time: " : "", lv, f_ops);
    f_ops = f_declined = 0;
    fops = false;
    cpu.fp = (uam_cpu_fp){ 0 };
    start.fp_acc = start.fp_last = start.fp_res = 0;
}

static void level_b(unsigned n, uint64_t seed, bool f, bool v)
{
    uam_builder b32, b64;
    uam_builder_init(&b32, 32);
    uam_builder_init(&b64, 64);
    with_mem = true;
    fops = f;
    vops = v;
    const char *const lv = f ? "F" : v ? "V" : "B";
    unsigned made = 0, runs = 0;
    for (unsigned i = 0; i < n && failures < 5; i++) {
        rng_state = seed * (f ? 0xD6E8FEB86659FD93ULL : v ? 0xA0761D6478BD642FULL : 0x9E3779B97F4A7C15ULL) + i + 1;
        unsigned aw = chance(50) ? 32 : 64;
        uam_block *raw = gen_block(aw == 32 ? &b32 : &b64, aw);
        char err[256];
        if (!raw || !verify_block(raw, err, sizeof(err))) {
            fprintf(stderr, "test_jitdiff: generator made an invalid block (level %s, block %u): %s\n",
                    lv, i, err);
            if (raw)
                uam_print_block(stderr, raw, NULL);
            failures++;
            uam_block_free(raw);
            continue;
        }
        made++;
        random_start();
        if (f)
            f_start();
        /* stop conditions: none, every deadline, an exit already requested, the device
         * requesting one at its first or second access */
        bool bad = false;
        for (unsigned s = 0; s < raw->n_guest + 5 && !bad; s++) {
            start.deadline = UINT64_MAX;
            start.exit_request = false;
            dev_exit_at = 0;
            if (s >= 1 && s <= raw->n_guest + 1)
                start.deadline = ICOUNT0 + s - 1;
            else if (s == raw->n_guest + 2)
                start.exit_request = true;
            else if (s >= raw->n_guest + 3)
                dev_exit_at = s - raw->n_guest - 2;
            checks++;
            runs++;
            if (diff_block(raw, false)) {
                char what[96];
                snprintf(what, sizeof(what), "level %s: block %u of seed %llu (aw %u, stop case %u)",
                         lv, i, (unsigned long long)seed, aw, s);
                report(raw, what);
                bad = true;
            }
        }
        if (!bad)
            uam_block_free(raw);
    }
    uam_builder_free(&b32);
    uam_builder_free(&b64);
    if (f)
        f_end(lv);
    if (v) {
        checks++;
        if (f_declined) {
            failures++;
            fprintf(stderr, "FAIL level V: the JIT declined %lu blocks\n", f_declined);
        }
        f_declined = 0;
    }
    vops = false;
    printf("test_jitdiff: level %s: %u random blocks, %u start states, seed %llu\n", lv, made,
           runs, (unsigned long long)seed);
}

/* ---- privilege: data-TLB entries belong to one privilege level ----------------- */

/* test_isa with a translation that depends on cpu->priv: at level 1 the first RAM
 * page is read-only. */
static uam_status xlate_priv(uam_cpu *c, uint64_t va, uam_xlate_kind kind, uam_xlate *out)
{
    if (c->priv == 1 && kind == UAM_XLATE_STORE && (va >> UAM_PAGE_SHIFT) == (RAM_BASE >> UAM_PAGE_SHIFT)) {
        out->fault = 1;
        return UAM_ERR_XLATE;
    }
    out->paddr = va;
    out->fixed = true;
    return UAM_OK;
}

/* A store that succeeds at level 0 (filling the data-TLB) must fault at level 1, in
 * the JIT as in the interpreter. Both address forms: the constant-address probe and
 * the computed one. Each level runs a block translated at it, as the tcache keeps it,
 * and the levels alternate, so that each finds the other's entries in place. */
static void level_priv(void)
{
    uam_isa isa = test_isa;
    isa.translate = xlate_priv;
    cpu.isa = &isa;
    with_mem = true;
    dev_exit_at = 0;
    uam_builder b;
    uam_builder_init(&b, 32);
    for (int computed = 0; computed < 2; computed++) {
        uam_block *blks[2];
        for (unsigned priv = 0; priv < 2; priv++) {
            uam_imark(&b, 0x3000, 4);
            uam_ref addr = computed ? uam_get(&b, 32, ADDR_SLOTS) : uam_imm(&b, RAM_BASE + 0x100);
            uam_st(&b, 32, UAM_ACC_LE, addr, uam_get(&b, 32, 0), NONE);
            uam_exit(&b, NONE, uam_imm(&b, 0x3004), UAM_EXIT_JUMP);
            blks[priv] = uam_builder_finish(&b);
            cpu.priv = priv;
            uam_jit_compile(ex.jit, blks[priv]);
        }
        memset(&start, 0, sizeof(start));
        for (unsigned i = 0; i < 4; i++)
            start.regfile[ADDR_SLOTS + i] = (uint8_t)((RAM_BASE + 0x100) >> (8 * i));
        start.icount = ICOUNT0;
        start.deadline = UINT64_MAX;
        static outcome o;
        for (unsigned round = 0; round < 4; round++) {
            const unsigned priv = round & 1;
            cpu.priv = priv;
            for (int jit = 0; jit < 2; jit++) {
                run_one(blks[priv], jit, false, &o);   /* warm: the level-0 run filled the TLB */
                bool fault = o.r.kind == UAM_BR_FAULT && o.r.exc.kind == UAM_EXC_STORE_XLATE;
                checks++;
                if (fault != (priv == 1)) {
                    fprintf(stderr, "FAIL privilege: %s store (%s address) at level %u: %s\n",
                            jit ? "JIT" : "interpreter", computed ? "computed" : "constant", priv,
                            fault ? "faulted" : "did not fault");
                    failures++;
                }
            }
        }
        uam_block_free(blks[0]);
        uam_block_free(blks[1]);
    }
    uam_builder_free(&b);
    cpu.priv = 0;
    cpu.isa = &test_isa;
    uam_cpu_dtlb_flush(&cpu);
    printf("test_jitdiff: privilege: data-TLB per level checked\n");
}

/* ---- links across privilege levels and code keys --------------------------------- */

/* The JIT's links as the run loop makes them: a block runs with a chain budget, its EXIT
 * misses, and the next block the run loop enters at the EXIT's target gets linked to it.
 * The run loop keeps one block per (pc, privilege level, code key); here each key has its
 * own blocks at the same pcs: a source at LK_SRC whose EXIT goes to LK_T1 (a constant
 * target: a direct link) or to the pc in the address slot (computed: the EXIT's own slot,
 * then the jump table), and targets at LK_T1 and LK_T2 that write the key's marker and
 * leave to LK_OUT, where no block is. A run of a source that chains must land in a target
 * of its own key: the marker says which one ran. */
#define LK_SRC  0x5000u
#define LK_T1   0x6000u
#define LK_T2   0x6100u
#define LK_OUT  0x7000u
#define LK_MARK 8u        /* regfile offset of the marker */
#define LK_KEYS 10u

typedef struct lk_key {
    unsigned   priv;
    uint64_t   code;
    uam_block *src_direct, *src_computed, *t1, *t2;
} lk_key;

static lk_key   lk[LK_KEYS];
static unsigned lk_n;

static uint64_t lk_marker(unsigned k, unsigned t) { return 0x4D00u + 16u * k + t; }

static uam_block *lk_target(uam_builder *b, uint64_t pc, uint64_t marker)
{
    uam_builder_begin(b, pc);
    uam_imark(b, pc, 4);
    uam_put(b, 64, LK_MARK, uam_imm(b, marker), NONE);
    uam_exit(b, NONE, uam_imm(b, LK_OUT), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

static uam_block *lk_source(uam_builder *b, bool computed)
{
    uam_builder_begin(b, LK_SRC);
    uam_imark(b, LK_SRC, 4);
    uam_exit(b, NONE, computed ? uam_get(b, 64, ADDR_SLOTS) : uam_imm(b, LK_T1), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

static void lk_enter(unsigned k)
{
    cpu.priv = lk[k].priv;
    cpu.code_key = lk[k].code;
}

/* One block run as the run loop runs it (it may chain and be linked to). */
static uam_block_result lk_run(const uam_block *blk, uint32_t *hops)
{
    uam_jit_chain ch = { .budget = 8, .link = true };
    uam_block_result r;
    memset(regfile + LK_MARK, 0, 8);
    cpu.exit_request = false;
    cpu.icount_deadline = UINT64_MAX;
    uam_jit_run(ex.jit, blk, temps, &ch, &r);
    *hops = ch.hops;
    return r;
}

/* Every key's blocks compiled, each under its key. */
static void lk_compile(void)
{
    for (unsigned k = 0; k < LK_KEYS; k++) {
        lk_enter(k);
        uam_jit_compile(ex.jit, lk[k].src_direct);
        uam_jit_compile(ex.jit, lk[k].src_computed);
        uam_jit_compile(ex.jit, lk[k].t1);
        uam_jit_compile(ex.jit, lk[k].t2);
    }
}

static uint64_t lk_mark(void)
{
    uint64_t v;
    memcpy(&v, regfile + LK_MARK, 8);
    return v;
}

static void lk_fail(const char *what, unsigned k, uint64_t got, uint64_t want)
{
    fprintf(stderr, "FAIL links: %s (key %u: priv %u, code key 0x%llx): got 0x%llx, want 0x%llx\n",
            what, k, lk[k].priv, (unsigned long long)lk[k].code, (unsigned long long)got,
            (unsigned long long)want);
    failures++;
}

/* Key k runs its source (constant or computed EXIT to `target`) to its end, as the run
 * loop would: if the EXIT chained, the target block that ran must be k's; if it missed,
 * the run loop enters k's target block next (which links the EXIT to it). Returns
 * whether the source chained. */
static bool lk_go(unsigned k, bool computed, uint64_t target)
{
    lk_enter(k);
    for (unsigned i = 0; i < 4; i++)
        regfile[ADDR_SLOTS + i] = (uint8_t)(target >> (8 * i));
    memset(regfile + ADDR_SLOTS + 4, 0, 4);
    const uam_block *tb = target == LK_T1 ? lk[k].t1 : lk[k].t2;
    const uint64_t want = lk_marker(k, target == LK_T1 ? 1 : 2);
    uint32_t hops;
    uam_block_result r = lk_run(computed ? lk[k].src_computed : lk[k].src_direct, &hops);
    checks++;
    if (r.kind != UAM_BR_NEXT) {
        lk_fail("source did not end in NEXT", k, r.kind, UAM_BR_NEXT);
        return false;
    }
    if (hops) {
        if (lk_mark() != want || r.pc != LK_OUT)
            lk_fail(computed ? "computed EXIT chained into another key's block"
                             : "direct link into another key's block", k, lk_mark(), want);
        return true;
    }
    if (r.pc != target || lk_mark() != 0) {
        lk_fail("unchained source ended elsewhere", k, r.pc, target);
        return false;
    }
    r = lk_run(tb, &hops);
    checks++;
    if (r.kind != UAM_BR_NEXT || r.pc != LK_OUT || lk_mark() != want)
        lk_fail("target block", k, lk_mark(), want);
    return false;
}

/* Every way a source reaches its target, for key k: a direct link, the computed EXIT's
 * own slot (LK_T1) and the jump table (LK_T2, the slot holding LK_T1). Each is run until
 * it chains (a miss, its link, then the chain); miss[w] counts the runs of way w that
 * missed. */
static void lk_round(unsigned k, unsigned miss[3])
{
    for (unsigned w = 0; w < 3; w++) {
        unsigned tries = 0;
        while (!lk_go(k, w != 0, w == 2 ? LK_T2 : LK_T1)) {
            miss[w]++;
            if (++tries == 3) {
                lk_fail("a source never chained", k, w, 0);
                break;
            }
        }
    }
}

/* A pending link must not be made after the key changed between the miss and the next
 * block (an interrupt taken by the run loop, a hook): the run loop then enters a block of
 * the new key at the same pc. Key a's source misses (in a new epoch, so that nothing is
 * linked; for the jump table, after its own slot is linked to LK_T1); key b's target at
 * that pc runs; back at key a, the source must not reach b's block. */
static void lk_pending(unsigned a, unsigned b, bool computed, uint64_t target)
{
    cpu.xlate_gen++;
    if (target == LK_T2)
        (void)lk_go(a, true, LK_T1);
    lk_enter(a);
    for (unsigned i = 0; i < 4; i++)
        regfile[ADDR_SLOTS + i] = (uint8_t)(target >> (8 * i));
    memset(regfile + ADDR_SLOTS + 4, 0, 4);
    uint32_t hops;
    uam_block_result r = lk_run(computed ? lk[a].src_computed : lk[a].src_direct, &hops);
    checks++;
    if (hops || r.pc != target) {
        lk_fail("pending: the source chained after an epoch move", a, hops, 0);
        return;
    }
    lk_enter(b);   /* the key changes before the run loop's next block */
    const uint64_t want = lk_marker(b, target == LK_T1 ? 1 : 2);
    r = lk_run(target == LK_T1 ? lk[b].t1 : lk[b].t2, &hops);
    checks++;
    if (lk_mark() != want)
        lk_fail("pending: the other key's target block", b, lk_mark(), want);
    (void)lk_go(a, computed, target);   /* a must never reach b's block */
    (void)lk_go(a, computed, target);
}

static void level_links(void)
{
    with_mem = false;
    dev_exit_at = 0;
    uam_builder b;
    uam_builder_init(&b, 32);
    lk_n = LK_KEYS;
    for (unsigned k = 0; k < LK_KEYS; k++) {
        lk[k].priv = k & 1;
        lk[k].code = k >> 1 ? 0x5500u + (k >> 1) : 0;
        lk[k].src_direct = lk_source(&b, false);
        lk[k].src_computed = lk_source(&b, true);
        lk[k].t1 = lk_target(&b, LK_T1, lk_marker(k, 1));
        lk[k].t2 = lk_target(&b, LK_T2, lk_marker(k, 2));
    }
    /* the arena filling up in between drops the blocks compiled before: all of them again */
    const uint64_t flushes = ex.stats.jit_arena_flushes;
    lk_compile();
    if (ex.stats.jit_arena_flushes != flushes)
        lk_compile();
    memset(regfile, 0, REGFILE);
    cpu.icount = ICOUNT0;

    /* a pending link and a change of key before the next block, at the same pc: direct,
     * computed slot, jump table; by privilege level and by code key */
    static const unsigned pairs[][2] = { { 0, 1 }, { 1, 0 }, { 0, 2 }, { 3, 2 } };
    for (unsigned p = 0; p < UAM_ARRAY_LEN(pairs); p++) {
        lk_pending(pairs[p][0], pairs[p][1], false, LK_T1);
        lk_pending(pairs[p][0], pairs[p][1], true, LK_T1);
        lk_pending(pairs[p][0], pairs[p][1], true, LK_T2);
    }

    /* two keys alternating (privilege level), then four (level and code key) */
    unsigned miss[3];
    for (unsigned nk = 2; nk <= 4; nk += 2) {
        memset(miss, 0, sizeof(miss));
        for (unsigned k = 0; k < nk; k++)
            lk_round(k, miss);   /* warm-up */
        memset(miss, 0, sizeof(miss));
        const uint64_t unlinks = ex.stats.jit_unlinks;
        for (unsigned round = 0; round < 6; round++)
            for (unsigned k = 0; k < nk; k++)
                lk_round(k, miss);
        printf("test_jitdiff: links: %u keys alternating: misses direct=%u slot=%u table=%u\n",
               nk, miss[0], miss[1], miss[2]);
        /* a change of key keeps every link: only the jump table's entry, which the keys
         * share at LK_T2, is made again */
        checks++;
        if (miss[0] || miss[1] || ex.stats.jit_unlinks != unlinks) {
            fprintf(stderr, "FAIL links: %u keys alternating: links lost at a change of key "
                    "(misses direct=%u slot=%u, unlinks=%llu)\n", nk, miss[0], miss[1],
                    (unsigned long long)(ex.stats.jit_unlinks - unlinks));
            failures++;
        }
    }

    /* eight keys fit; a ninth takes the oldest key's value, and that key, back, gets a
     * new one: its slots miss (none of its old entries may match), its direct links stay */
    cpu.xlate_gen++;
    for (unsigned k = 0; k < 8; k++)
        lk_round(k, miss);
    memset(miss, 0, sizeof(miss));
    for (unsigned k = 0; k < 8; k++)
        lk_round(k, miss);
    checks++;
    if (miss[0] || miss[1]) {
        fprintf(stderr, "FAIL links: eight keys: links lost (misses direct=%u slot=%u)\n",
                miss[0], miss[1]);
        failures++;
    }
    lk_round(8, miss);
    memset(miss, 0, sizeof(miss));
    lk_round(0, miss);
    checks++;
    if (miss[0] || miss[1] != 1) {
        fprintf(stderr, "FAIL links: the key a ninth one displaced: misses direct=%u (want 0) "
                "slot=%u (want 1)\n", miss[0], miss[1]);
        failures++;
    }

    /* every key's links die when the translation changes */
    for (unsigned k = 0; k < 4; k++)
        lk_round(k, miss);
    cpu.xlate_gen++;
    for (unsigned k = 0; k < 4; k++) {
        lk_enter(k);
        for (unsigned w = 0; w < 2; w++) {
            for (unsigned i = 0; i < 8; i++)
                regfile[ADDR_SLOTS + i] = (uint8_t)((uint64_t)LK_T1 >> (8 * i));
            uint32_t hops;
            (void)lk_run(w ? lk[k].src_computed : lk[k].src_direct, &hops);
            checks++;
            if (hops)
                lk_fail("a link survived a change of translation", k, hops, 0);
            (void)lk_run(lk[k].t1, &hops);   /* links it again */
        }
    }

    /* ten keys cycling, forwards and backwards: more keys than the JIT keeps values for */
    memset(miss, 0, sizeof(miss));
    for (unsigned round = 0; round < 4; round++)
        for (unsigned k = 0; k < LK_KEYS; k++)
            lk_round(k, miss);
    for (unsigned round = 0; round < 3; round++)
        for (unsigned k = LK_KEYS; k-- > 0;)
            lk_round(k, miss);
    printf("test_jitdiff: links: %u keys cycling: misses direct=%u slot=%u table=%u\n",
           LK_KEYS, miss[0], miss[1], miss[2]);
    checks++;
    if (miss[0] > LK_KEYS) {   /* at most each key's first link after the last epoch */
        fprintf(stderr, "FAIL links: %u keys cycling: direct links lost (%u misses)\n", LK_KEYS,
                miss[0]);
        failures++;
    }

    for (unsigned k = 0; k < LK_KEYS; k++) {
        uam_block_free(lk[k].src_direct);
        uam_block_free(lk[k].src_computed);
        uam_block_free(lk[k].t1);
        uam_block_free(lk[k].t2);
    }
    uam_builder_free(&b);
    cpu.priv = 0;
    cpu.code_key = 0;
    memset(regfile, 0, REGFILE);
    printf("test_jitdiff: links: %u keys, pending links across a change of key checked\n", lk_n);
}

/* ---- the time part: a hart on a cycle clock ---------------------------------------- */

#define CYCLES0 50000u

/* A cycle clock for cpu.cycles: ratio 1 half the time, else num/den < 1, from an epoch
 * near the start (sched.h, uam_cycle_node; what sealing builds, without a machine). */
static void t_clock(void)
{
    memset(&cnode, 0, sizeof(cnode));
    cnode.node.clock.brick.type = &uam_cycle_clock_type;
    cnode.node.open = cnode.node.running = true;
    const uint64_t den = chance(50) ? 1 : 2 + rn(6);
    cnode.node.den = cnode.node.div = (uint32_t)den;
    cnode.node.num = cnode.node.mul = den == 1 ? 1 : 1 + rn((unsigned)den - 1);
    cnode.node.t0 = rn(5000);
    cnode.node.c0 = CYCLES0 - rn(100);
    cnode.cycles = &cpu.cycles;
    cpu.clock = &cnode.node.clock;
}

/* Random static costs on every IMARK: mostly 1 (written as 0 or 1), some 2..20, a few up
 * to the most an IMARK holds. */
static void t_costs(uam_block *blk)
{
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        uam_insn *in = &blk->insn[i];
        if (in->op != UAM_OP_IMARK)
            continue;
        const unsigned r = rn(100);
        const uint32_t c = r < 55 ? rn(2) : r < 85 ? 2 + rn(3) : r < 96 ? 5 + rn(16)
                         : 21 + rn(UAM_IMARK_COST_MAX - 20);
        in->flags = (uint16_t)((in->flags & ~UAM_IMARK_COST_MASK) | c << UAM_IMARK_COST_SHIFT);
    }
}

/* Every stop case of a block in time: none; every deadline from the start to past its
 * whole cost (at most 48 of them); 8 random ones within it; an exit already requested;
 * the device requesting one at its first or second access. */
static unsigned t_cases(uam_block *raw, const char *what)
{
    start.deadline = UINT64_MAX;
    start.exit_request = false;
    dev_exit_at = 0;
    restore(&start);
    poison_temps();
    (void)uam_interp_block_cycles(&cpu, raw, &test_isa.helpers, temps);
    const uint64_t cost = cpu.cycles - start.cycles;
    const unsigned nd = cost + 2 < 48 ? (unsigned)cost + 2 : 48;
    unsigned runs = 0;
    for (unsigned s = 0; s < 1 + nd + 8 + 3; s++) {
        start.deadline = UINT64_MAX;
        start.exit_request = false;
        dev_exit_at = 0;
        if (s >= 1 && s <= nd)
            start.deadline = start.cycles + s - 1;
        else if (s > nd && s <= nd + 8)
            start.deadline = start.cycles + rnd() % (cost + 2);
        else if (s == nd + 9)
            start.exit_request = true;
        else if (s > nd + 9)
            dev_exit_at = s - nd - 9;
        checks++;
        runs++;
        if (diff_block(raw, false)) {
            char w[160];
            snprintf(w, sizeof(w), "%s (stop case %u, deadline %llu)", what, s,
                     (unsigned long long)start.deadline);
            report(clone_block(raw), w);
            break;
        }
    }
    return runs;
}

static void level_t(unsigned n, uint64_t seed, bool f)
{
    uam_builder b32, b64;
    uam_builder_init(&b32, 32);
    uam_builder_init(&b64, 64);
    b32.costs = b64.costs = true;
    with_mem = true;
    fops = f;
    const char *const lv = f ? "TF" : "T";
    unsigned made = 0, runs = 0;
    for (unsigned i = 0; i < n && failures < 5; i++) {
        rng_state = seed * (f ? 0x94D049BB133111EBULL : 0xC2B2AE3D27D4EB4FULL) + i + 1;
        t_clock();
        unsigned aw = chance(50) ? 32 : 64;
        uam_block *raw = gen_block(aw == 32 ? &b32 : &b64, aw);
        char err[256];
        if (!raw || !verify_block(raw, err, sizeof(err))) {
            fprintf(stderr, "test_jitdiff: generator made an invalid block (time, level %s, block %u): %s\n",
                    lv, i, err);
            failures++;
            uam_block_free(raw);
            continue;
        }
        t_costs(raw);
        made++;
        random_start();
        start.cycles = CYCLES0 + rn(1000);
        if (f)
            f_start();
        char what[96];
        snprintf(what, sizeof(what), "level %s: block %u of seed %llu (aw %u)", lv, i,
                 (unsigned long long)seed, aw);
        runs += t_cases(raw, what);
        uam_block_free(raw);
    }
    uam_builder_free(&b32);
    uam_builder_free(&b64);
    if (f)
        f_end(lv);
    printf("test_jitdiff: time: level %s: %u random blocks, %u start states, seed %llu\n", lv,
           made, runs, (unsigned long long)seed);
}

/* Level TC: level C's patterns in time (pattern 8 keeps a compare's flags across a
 * continuation IMARK, whose cost is then added without touching them). */
static void level_tc(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    b.costs = true;
    with_mem = false;
    unsigned n = 0;
    for (unsigned p = 0; p < 10 && failures < 5; p++)
        for (unsigned it = 0; it < 60; it++) {
            t_clock();
            pattern(&b, p);
            uam_block *blk = uam_builder_finish(&b);
            t_costs(blk);
            for (unsigned i = 0; i < ADDR_SLOTS; i++)
                start.regfile[i] = chance(40) ? (uint8_t)rn(2) : (uint8_t)val(8);
            start.icount = ICOUNT0;
            start.cycles = CYCLES0 + rn(1000);
            char what[64];
            snprintf(what, sizeof(what), "level TC: pattern %u", p);
            n += t_cases(blk, what);
            uam_block_free(blk);
        }
    uam_builder_free(&b);
    printf("test_jitdiff: time: level TC: %u pattern runs\n", n);
}

/* Level TL: long blocks (130 to 400 instructions, a device load now and then, costs): a
 * count of more than 127 instructions pending at a stop, a bridge or the exit. */
static void level_tl(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    b.costs = true;
    with_mem = true;
    unsigned n = 0;
    for (unsigned it = 0; it < 24 && failures < 5; it++) {
        t_clock();
        gen g = { .b = &b, .aw = 32, .pc = 0x6000 };
        uam_builder_begin(&b, g.pc);
        const unsigned len = 130 + rn(270);
        for (unsigned i = 0; i < len; i++, g.pc += 4) {
            uam_imark(&b, g.pc, 4);
            if (chance(2))
                gen_cost(&g);
            if (i > 120 && chance(3)) {
                const unsigned at = 4 * rn(8);
                uam_put(&b, 32, at, uam_ld(&b, 32, UAM_ACC_LE, uam_imm(&b, DEV_BASE + 8), NONE),
                        NONE);
            }
            const unsigned at = 32 + 4 * rn(4);
            const uam_ref x = operand(&g, 32), y = operand(&g, 32);
            uam_put(&b, 32, at, uam_binop(&b, UAM_OP_ADD, 32, x, y), NONE);
        }
        uam_exit(&b, NONE, uam_imm(&b, 0x6000), UAM_EXIT_JUMP);
        uam_block *blk = uam_builder_finish(&b);
        for (uint32_t i = 0; i < blk->n_insn; i++)   /* small costs: deadlines past 127 */
            if (blk->insn[i].op == UAM_OP_IMARK)
                blk->insn[i].flags = (uint16_t)((blk->insn[i].flags & ~UAM_IMARK_COST_MASK)
                                                | rn(3) << UAM_IMARK_COST_SHIFT);
        random_start();
        start.cycles = CYCLES0 + rn(1000);
        char what[64];
        snprintf(what, sizeof(what), "level TL: block %u (%u instructions)", it, len);
        n += t_cases(blk, what);
        /* and deadlines past the first 127 instructions */
        for (unsigned d = 0; d < 24 && failures < 5; d++) {
            start.deadline = start.cycles + 128 + rn(len);
            start.exit_request = false;
            dev_exit_at = 0;
            checks++;
            n++;
            if (diff_block(blk, false)) {
                report(clone_block(blk), what);
                break;
            }
        }
        uam_block_free(blk);
    }
    uam_builder_free(&b);
    printf("test_jitdiff: time: level TL: %u long-block runs\n", n);
}

static void level_td(void)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    with_mem = true;
    unsigned n = 0;
    for (unsigned p = 0; p < 9 && failures < 5; p++)
        for (unsigned it = 0; it < 40; it++) {
            t_clock();
            d_pattern(&b, p);
            uam_block *blk = uam_builder_finish(&b);
            t_costs(blk);
            random_start();
            start.cycles = CYCLES0 + rn(1000);
            char what[64];
            snprintf(what, sizeof(what), "level TD: pattern %u", p);
            n += t_cases(blk, what);
            uam_block_free(blk);
        }
    uam_builder_free(&b);
    printf("test_jitdiff: time: level TD: %u pattern runs\n", n);
}

/* Level TR: a ring of blocks at TR_PC + 0x100 k, each a few instructions with costs (a
 * device load among them: a bridge that reads the time), ending in an EXIT to the next or
 * (computed, through an address slot) to another, with now and then a guarded EXIT out of
 * the middle; three timers on the root, each re-armed at its own period from its
 * callback. Run as the run loop runs a hart on a cycle clock: fire what is due, the
 * deadline at the first cycle at or past the next timer (or the end), a block. */
#define TR_PC   0x8000u
#define TR_N    6u
#define TR_END  3000u      /* root ticks the run goes on for */

typedef struct tr_timer { uam_timer t; unsigned id; uint64_t period; } tr_timer;
static tr_timer tr_timers[3];
static uint64_t tr_hops, tr_fires, tr_stops;   /* chained blocks, timers fired, blocks stopped */

static void tr_fire(void *ctx)
{
    tr_timer *x = ctx;
    log_ev(EV_TIMER, x->id, cpu.cycles, cpu.icount);
    tr_fires++;
    uam_timer_arm(&sched, &x->t, uam_sched_now(&sched) + x->period);
}

static uam_block *tr_block(uam_builder *b, unsigned k)
{
    gen g = { .b = b, .aw = 32, .pc = TR_PC + 0x100u * k };
    uam_builder_begin(b, g.pc);
    const unsigned n = 1 + rn(5);
    for (unsigned i = 0; i < n; i++, g.pc += 4) {
        uam_imark(b, g.pc, 4);
        if (chance(30))
            gen_cost(&g);
        if (chance(30)) {
            const unsigned at = 4 * rn(8);
            uam_put(b, 32, at, uam_ld(b, 32, UAM_ACC_LE, uam_imm(b, DEV_BASE + 8), NONE), NONE);
        }
        const unsigned at = 32 + 4 * rn(4);
        const uam_ref x = operand(&g, 32), y = operand(&g, 32);
        uam_put(b, 32, at, uam_binop(b, UAM_OP_ADD, 32, x, y), NONE);
        if (i + 1 < n && chance(15)) {
            const uam_ref gd = temp_of(&g, 1);
            uam_exit(b, gd, uam_imm(b, TR_PC + 0x100u * rn(TR_N)), UAM_EXIT_JUMP);
        }
    }
    if (chance(70))
        uam_exit(b, NONE, uam_imm(b, TR_PC + 0x100u * ((k + 1) % TR_N)), UAM_EXIT_JUMP);
    else   /* slot 0..TR_N-1 holds the pc of ring block (k + slot) % TR_N */
        uam_exit(b, NONE, uam_get(b, 32, ADDR_SLOTS + 8 * rn(TR_N)), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

/* One run of the ring from `st`, on the JIT (chaining up to `budget` blocks a run) or on
 * the interpreter. */
static void tr_run(uam_block *const *ring, bool jit, uint32_t budget, const state *st,
                   const uint64_t first[3], outcome *o)
{
    restore(st);
    poison_temps();
    uam_sched_cancel_all(&sched);
    for (unsigned k = 0; k < 3; k++)
        uam_timer_arm(&sched, &tr_timers[k].t, first[k]);
    uint64_t pc = TR_PC;
    o->r = (uam_block_result){ .kind = UAM_BR_NEXT, .pc = pc };
    for (unsigned guard = 0; guard < 100000; guard++) {
        if (uam_sched_now(&sched) >= TR_END)
            break;
        uam_sched_run_due(&sched);
        const uint64_t next = uam_sched_next(&sched), now = uam_sched_now(&sched);
        uint64_t deadline = next == UINT64_MAX ? UINT64_MAX
                          : next <= now ? cpu.cycles : uam_cycle_first(&cnode, next);
        const uint64_t end = uam_cycle_first(&cnode, TR_END);
        cpu.icount_deadline = deadline < end ? deadline : end;
        cpu.exit_request = false;
        const uam_block *blk = ring[(pc - TR_PC) / 0x100u];
        if (jit) {
            uam_jit_chain ch = { .budget = budget, .link = true };
            uam_jit_run_cycles(ex.jit, blk, temps, &ch, &o->r);
            tr_hops += ch.hops;
            tr_stops += o->r.kind == UAM_BR_INTERRUPTED;
        } else {
            o->r = uam_interp_block_cycles(&cpu, blk, &test_isa.helpers, temps);
        }
        if (o->r.kind != UAM_BR_NEXT && o->r.kind != UAM_BR_INTERRUPTED)
            break;
        pc = o->r.pc;
    }
    capture(&o->s);
    o->n_ev = n_ev;
    memcpy(o->ev, events, sizeof(ev) * (n_ev < MAX_EV ? n_ev : MAX_EV));
}

static void level_tr(unsigned rounds)
{
    uam_builder b;
    uam_builder_init(&b, 32);
    b.costs = true;
    with_mem = false;
    dev_exit_at = 0;
    for (unsigned k = 0; k < 3; k++) {
        tr_timers[k].id = k;
        uam_timer_init(&tr_timers[k].t, tr_fire, &tr_timers[k]);
    }
    unsigned runs = 0;
    for (unsigned r = 0; r < rounds && failures < 5; r++) {
        t_clock();
        uam_block *raw[TR_N], *opt[TR_N];
        for (unsigned k = 0; k < TR_N; k++) {
            raw[k] = tr_block(&b, k);
            t_costs(raw[k]);
            /* small costs: many blocks and timer events in a run */
            for (uint32_t i = 0; i < raw[k]->n_insn; i++)
                if (raw[k]->insn[i].op == UAM_OP_IMARK && uam_imark_cost(&raw[k]->insn[i]) > 20)
                    raw[k]->insn[i].flags &= (uint16_t)~UAM_IMARK_COST_MASK;
            opt[k] = clone_block(raw[k]);
            if (!uam_optimize(opt[k]))
                failures++;
        }
        /* the arena filling up while the ring compiles drops the blocks compiled before:
         * compile the ring again, into the fresh arena */
        const uint64_t flushes = ex.stats.jit_arena_flushes;
        for (unsigned k = 0; k < TR_N; k++)
            uam_jit_compile(ex.jit, opt[k]);
        if (ex.stats.jit_arena_flushes != flushes)
            for (unsigned k = 0; k < TR_N; k++)
                uam_jit_compile(ex.jit, opt[k]);
        random_start();
        memset(start.regfile, 0, 64);
        for (unsigned s = 0; s < TR_N; s++) {
            const uint64_t t = TR_PC + 0x100u * ((s + r) % TR_N);
            memset(start.regfile + ADDR_SLOTS + 8 * s, 0, 8);
            memcpy(start.regfile + ADDR_SLOTS + 8 * s, &t, 4);
        }
        start.cycles = CYCLES0 + rn(1000);
        start.deadline = UINT64_MAX;
        start.exit_request = false;
        uint64_t first[3];
        for (unsigned k = 0; k < 3; k++) {
            first[k] = rn(400);
            tr_timers[k].period = 1 + rn(k == 0 ? 40 : 400);
        }
        static outcome ref, got;
        tr_run(raw, false, 0, &start, first, &ref);
        for (unsigned v = 0; v < 3; v++) {
            const uint32_t budget = v == 0 ? 0 : v == 1 ? 1 + rn(3) : 64;
            tr_run(opt, true, budget, &start, first, &got);
            checks++;
            runs++;
            if (!same_outcome(&ref, &got, false)) {
                failures++;
                fprintf(stderr, "FAIL level TR: round %u, chain budget %u (clock %llu/%llu):\n",
                        r, budget, (unsigned long long)cnode.node.num,
                        (unsigned long long)cnode.node.den);
                same_outcome(&ref, &got, true);
                for (unsigned k = 0; k < TR_N; k++)
                    uam_print_block(stderr, raw[k], NULL);
                break;
            }
        }
        uam_sched_cancel_all(&sched);
        for (unsigned k = 0; k < TR_N; k++) {
            uam_block_free(raw[k]);
            uam_block_free(opt[k]);
        }
    }
    uam_builder_free(&b);
    printf("test_jitdiff: time: level TR: %u ring runs: %llu blocks chained, %llu stopped in "
           "a block, %llu timers fired\n", runs, (unsigned long long)tr_hops,
           (unsigned long long)tr_stops, (unsigned long long)tr_fires);
}

static void level_time(unsigned n, uint64_t seed)
{
    const int c0 = checks, f0 = failures;
    rng_state = seed ^ 0x7469D3E5ULL;
    t_clock();
    if (uam_exec_init(&ex, &cpu, &sched) != UAM_OK || !uam_exec_set_jit(&ex, true)) {
        fprintf(stderr, "test_jitdiff: time: no JIT\n");
        failures++;
        return;
    }
    timed = true;
    big_costs = true;
    level_t(n / 2, seed, false);
    level_t(n / 6, seed, true);
    level_tc();
    level_td();
    level_tl();
    big_costs = false;   /* the rings run many blocks */
    level_tr(300);
    timed = false;
    uam_exec_fini(&ex);
    cpu.clock = NULL;
    printf("test_jitdiff: time: %d/%d checks passed\n", (checks - c0) - (failures - f0),
           checks - c0);
}

int main(int argc, char **argv)
{
    unsigned n = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 3000;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    setup();
    rng_state = seed;
    level_a();
    level_c();
    level_d();
    level_priv();
    level_links();
    level_b(n, seed, false, false);
    level_b(n / 3, seed, true, false);
    level_b(n / 3, seed, false, true);
    uam_exec_fini(&ex);
    printf("test_jitdiff: %d/%d checks passed\n", checks - failures, checks);
    level_time(n, seed);
    return failures ? 1 : 0;
}
