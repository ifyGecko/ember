/*
 * stepped.c - The stepped interpreter (uam/stepped.h; REDESIGN 23.6): a test executor that
 * runs a bus-timed hart's instructions as their bus cycles, from a bus-cycle table of its
 * ISA written apart from the lifter's schedule.
 *
 * The IR of one instruction runs in a form of the interpreter of its own, built here from
 * interp.c (UAM_INTERP_STEPPED: the bus form with every access handed to step_enter and
 * step_leave below, and a stop at every instruction after the first), outside the hot
 * group. The bus form's entry hands a placed hart's blocks here (its one test; no other
 * form, and no JIT, reaches this file). Per instruction:
 *
 *   step_begin   the instruction starts (after its IMARK charged its static cost): the
 *                table's begin, its first plan;
 *   step_enter   an IR access: the table's next data cycles are matched against it (the
 *                address and the direction); the cycles before the match are walked, a
 *                read the table names before it is made by the executor in the reference
 *                mode (a table-only read), and the access is made at its cycle;
 *   step_leave   after the access: its value (a pointer's byte plans what follows), the
 *                stall it returned, the hart's cycles back at the instruction's end;
 *   step_end     the instruction ended (the next IMARK, an EXIT, a WAIT, a TRAP): the
 *                remaining cycles walked, the cycles compared, the poll decided.
 *
 * Walking a cycle: the hart's time set to it (the instruction's start, the cycle, the
 * stalls so far), the timers due by then fired (bus timing's noting loop, so a line a
 * callback raises is stamped with the timer's due cycle), every device with a `sync` op
 * synced. An access is made at its cycle after the walk of that cycle (the timers due by
 * its time first, as bus timing's due-timer rule has it).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/device.h"
#include "uam/exec.h"
#include "uam/machine_core.h"
#include "uam/sched.h"
#include "uam/stepped.h"

typedef struct uam_stepped {
    const uam_bus_table *t;
    uam_stepped_mode     mode;
    uam_stepped_diff_fn  diff;
    void                *diff_ctx;
    uam_stepped_stats    stats;
    /* the machine's devices that have a sync op (found at the first instruction) */
    uam_device         **sync;
    uint32_t             n_sync;
    bool                 sync_found;
    /* the instruction being stepped */
    bool                 active;
    uint64_t             pc, start, stall;   /* stall: the stalls and steals taken so far */
    uint64_t             added[UAM_BUS_PLAN_MAX];   /* of them, those at each cycle */
    uint32_t             cost;
    unsigned             k;          /* the next cycle of the plan not walked */
    int                  acc;        /* the cycle of the access being made (-1: no cycle) */
    uint64_t             acc_at;     /* its time */
    uint64_t             known;
    uint64_t             val[UAM_BUS_PLAN_MAX];
    uam_bus_plan         plan;
    unsigned char        st[UAM_BUS_TABLE_STATE];
} uam_stepped;

/* ---- placement -------------------------------------------------------------------- */

uam_status uam_hart_set_stepped(uam_hart *h, const uam_bus_table *t, uam_stepped_mode mode,
                                uam_stepped_diff_fn diff, void *ctx)
{
    uam_machine *m = h->brick.machine;
    if (m && uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting the stepped interpreter: the world "
                "is sealed", uam_machine_name(m), h->name);
        return UAM_ERR_SEALED;
    }
    if (mode != UAM_STEPPED_REFERENCE && mode != UAM_STEPPED_CHECK)
        return UAM_ERR_INVALID;
    if (!t) {
        uam_stepped_free(h);
        return UAM_OK;
    }
    if (!h->stepped && !(h->stepped = calloc(1, sizeof *h->stepped)))
        return UAM_ERR_NOMEM;
    uam_stepped *s = h->stepped;
    free(s->sync);
    *s = (uam_stepped){ .t = t, .mode = mode, .diff = diff, .diff_ctx = ctx };
    uam_hart_set_jit(h, false);   /* the interpreter alone (uam_hart_set_jit refuses it) */
    return UAM_OK;
}

bool uam_hart_stepped(const uam_hart *h)
{
    return h->stepped != NULL;
}

void uam_hart_stepped_stats(const uam_hart *h, uam_stepped_stats *out)
{
    *out = h->stepped ? h->stepped->stats : (uam_stepped_stats){ 0 };
}

void uam_stepped_free(uam_hart *h)
{
    if (!h->stepped)
        return;
    free(h->stepped->sync);
    free(h->stepped);
    h->stepped = NULL;
}

const char *uam_stepped_misfit(const uam_hart *h)
{
    const uam_stepped *s = h->stepped;
    if (!s)
        return NULL;
    if (!h->bus_timing)
        return "it is placed with the stepped interpreter (uam_hart_set_stepped), which "
               "steps a bus-timed hart (uam_hart_set_bus_timing)";
    if (!s->t->isa || strcmp(s->t->isa, h->cpu->isa->name))
        return "it is placed with the stepped interpreter (uam_hart_set_stepped) with a "
               "bus-cycle table of another ISA";
    return NULL;
}

uint8_t uam_stepped_peek(uam_hart *h, uint64_t addr)
{
    uint64_t v = 0;
    (void)uam_bus_read(h->cpu->bus, addr, 1, UAM_ACC_LE | UAM_ACC_DEBUG, &v);
    return (uint8_t)v;
}

/* ---- the cycles ------------------------------------------------------------------- */

static uam_stepped *of(uam_cpu *cpu) { return cpu->hart->stepped; }

static void tell(uam_stepped *s, const uam_cpu *cpu, uam_stepped_diff_kind kind, int cycle,
                 int ir, uint64_t addr, bool write, unsigned what)
{
    s->stats.diffs++;
    if (!s->diff)
        return;
    const uam_stepped_diff d = { .kind = (uint8_t)kind, .what = (uint8_t)what, .write = write,
                                 .cycle = cycle, .ir = ir, .pc = s->pc, .start = s->start, .moved = s->stall,
                                 .icount = cpu->icount, .addr = addr };
    s->diff(s->diff_ctx, &d);
}

static void find_sync(uam_stepped *s, uam_machine *m)
{
    s->sync_found = true;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b)) {
        if (b->type->kind != UAM_KIND_DEVICE)
            continue;
        uam_device *d = uam_device_of(b);
        if (!uam_device_ops_of(d)->sync)
            continue;
        uam_device **n = realloc(s->sync, (s->n_sync + 1) * sizeof *n);
        if (!n)
            return;
        s->sync = n;
        s->sync[s->n_sync++] = d;
    }
}

/* The hart's time at cycle t: there, the timers due fired, the devices synced. */
static void tick(uam_stepped *s, uam_cpu *cpu, uint64_t t)
{
    cpu->cycles = t;
    uam_cycle_node *cc = uam_cycle_of(cpu->clock);
    uam_cycle_moved(cc);
    uam_exec *x = cpu->hart->exec;
    if (uam_sched_next(x->sched) <= uam_sched_now(x->sched))
        (void)uam_bus_run_due(x);
    for (uint32_t k = 0; k < s->n_sync; k++)
        uam_device_ops_of(s->sync[k])->sync(s->sync[k], uam_device_now(s->sync[k]));
    s->stats.cycles++;
}

/* The kind of steal-halting cycle i of the plan is (isa.h, steal_halts). */
static bool is_read(unsigned k) { return k == UAM_BC_READ || k == UAM_BC_IO_READ; }
static bool is_write(unsigned k) { return k == UAM_BC_WRITE || k == UAM_BC_IO_WRITE; }
static bool data(const uam_bus_cycle *c) { return is_read(c->kind) || is_write(c->kind); }

static unsigned halt_kind(const uam_stepped *s, unsigned i)
{
    const unsigned k = i < s->plan.n ? s->plan.c[i].kind : UAM_BC_INTERNAL;
    return is_read(k) ? UAM_STEAL_READ : is_write(k) ? UAM_STEAL_WRITE : UAM_STEAL_OTHER;
}

/* Cycle i of the instruction: the hart's time there (tick); then, at a data access of the
 * table, each steal due by it, if the model halts there: its cycles walked one by one (the
 * timers due in them fired, the devices synced) and cycle i again after them; a steal due
 * at a cycle that does not halt waits for the next. Bus timing's rule (bus_timing.c): a
 * steal is seen at the accesses, one due before an access taken at its own cycle where the
 * model halts on cycles that are no access, one due after the last access at the
 * instruction's end (the run loop, uam_bus_steal_inside) or at the boundary, so that the
 * time limit's rule covers it either way. */
static void walk(uam_stepped *s, uam_cpu *cpu, unsigned i)
{
    tick(s, cpu, s->start + s->stall + i);
    uam_exec *x = cpu->hart->exec;
    const unsigned k = i < s->plan.n ? s->plan.c[i].kind : UAM_BC_INTERNAL;
    while (x->bt.n_steal && (is_read(k) || is_write(k))) {
        uint64_t land = 0;
        const uint64_t a = cpu->cycles, n = uam_bus_steal_cycle(x, halt_kind(s, i), &land);
        if (!n)
            break;
        /* (the cycle it landed at: an earlier one that is no access, the walk's cycles
         * between it and this one moved by it) */
        const unsigned j = a - land <= i ? i - (unsigned)(a - land) : 0;
        s->stall += n;
        s->added[j < UAM_BUS_PLAN_MAX ? j : UAM_BUS_PLAN_MAX - 1] += n;
        s->stats.steals++;
        for (uint64_t t = 1; t <= n; t++)
            tick(s, cpu, a + t);
    }
}

static void replan(uam_stepped *s)
{
    memset(&s->plan, 0, sizeof s->plan);
    s->t->plan(s->t, s->st, s->val, s->known, &s->plan);
    if (s->plan.n > UAM_BUS_PLAN_MAX)
        s->plan.n = UAM_BUS_PLAN_MAX;
}

/* The table's cycle j, an access the IR does not make: a read made in the reference mode
 * (its value kept for the plans after it), reported either way. */
static void table_only(uam_stepped *s, uam_cpu *cpu, unsigned j)
{
    const uam_bus_cycle *c = &s->plan.c[j];
    const bool w = is_write(c->kind);
    for (unsigned i = s->k; i <= j; i++)
        walk(s, cpu, i);
    uint64_t v = 0;
    if (!w && s->mode == UAM_STEPPED_REFERENCE) {
        /* (a stall the device returns is not taken: the read stands where the IR has no
         * access, and the timeline stays the IR's) */
        uam_bus_hart *bt = &cpu->hart->exec->bt;
        const uint64_t at = cpu->cycles, li = bt->land_icount;
        const uint8_t nl = bt->n_land;
        (void)uam_bus_read(cpu->bus, c->addr, c->size ? c->size : 1, UAM_ACC_LE, &v);
        s->stats.own_reads++;
        if (cpu->cycles != at) {
            cpu->cycles = at;
            uam_cycle_moved(uam_cycle_of(cpu->clock));
            bt->n_land = nl;
            bt->land_icount = li;
        }
    }
    s->val[j] = v;
    s->known |= UINT64_C(1) << j;
    s->k = j + 1;
    tell(s, cpu, w ? UAM_SD_UNMADE_WRITE : UAM_SD_TABLE_ONLY, (int)j, -1, c->addr, w, c->what);
}

static void step_begin(uam_cpu *cpu, uint64_t pc, uint32_t cost)
{
    uam_stepped *s = of(cpu);
    if (!s->sync_found)
        find_sync(s, cpu->hart->brick.machine);
    s->active = true;
    s->pc = pc;
    s->cost = cost;
    s->start = cpu->cycles - cost;
    s->stall = 0;
    memset(s->added, 0, sizeof s->added);
    s->k = 0;
    s->known = 0;
    memset(s->val, 0, sizeof s->val);
    /* (the table reads the instruction's pc as the hart's: a continuation's too, which a
     * block reaches without an exit; the block's exit sets the pc after it either way) */
    cpu->pc = pc;
    s->t->begin(s->t, cpu->hart, s->st);
    s->stats.insns++;
}

/* An IR access of `size` bytes at addr: walked to its cycle and the hart's time set there;
 * returns the instruction's end as known (cycles before) less its stalls and steals so far,
 * which step_leave puts back with those it took since. */
static uint64_t step_enter(uam_cpu *cpu, uint64_t addr, unsigned size, bool store, uint32_t aux,
                           uint32_t cost)
{
    uam_stepped *s = of(cpu);
    const uint64_t end = cpu->cycles, stall0 = s->stall;
    /* the IR's own cycle for it: its offset plus the dynamic costs before it (ir.h), or at
     * the instruction's end without one */
    const uint64_t dyn = end - s->start - cost - s->stall;
    const int ir = aux ? (int)(aux - 1 + dyn) : (int)(end - s->start - s->stall);
    (void)size;
    for (;;) {
        replan(s);
        unsigned j = s->k;
        while (j < s->plan.n && !data(&s->plan.c[j]))
            j++;
        const bool here = j < s->plan.n && s->plan.c[j].addr == (uint32_t)addr
                          && is_write(s->plan.c[j].kind) == store;
        if (here) {
            for (unsigned i = s->k; i <= j; i++)
                walk(s, cpu, i);
            s->k = j + 1;
            s->acc = (int)j;
            s->acc_at = cpu->cycles;
            if (ir != (int)j)
                tell(s, cpu, UAM_SD_OFFSET, (int)j, ir, addr, store, s->plan.c[j].what);
            return end - stall0;
        }
        /* a later cycle of the plan names it: those before are the table's alone */
        unsigned j2 = j + 1;
        while (j2 < s->plan.n && !(data(&s->plan.c[j2]) && s->plan.c[j2].addr == (uint32_t)addr
                                   && is_write(s->plan.c[j2].kind) == store))
            j2++;
        if (j < s->plan.n && j2 < s->plan.n) {
            table_only(s, cpu, j);
            continue;
        }
        /* no cycle names it: made where the walk stands, in either mode (time never goes
         * back for the cycles still to walk) */
        cpu->cycles = s->start + s->stall + s->k;
        uam_cycle_moved(uam_cycle_of(cpu->clock));
        uam_exec *x = cpu->hart->exec;
        if (uam_sched_next(x->sched) <= uam_sched_now(x->sched))
            (void)uam_bus_run_due(x);
        s->acc = -1;
        s->acc_at = cpu->cycles;
        tell(s, cpu, UAM_SD_IR_ONLY, -1, ir, addr, store, 0);
        return end - stall0;
    }
}

static void step_leave(uam_cpu *cpu, uint64_t end, uint64_t v)
{
    uam_stepped *s = of(cpu);
    /* a stall the access returned moves the rest of the instruction (and its poll, at or
     * before it) */
    const uint64_t stall = cpu->cycles > s->acc_at ? cpu->cycles - s->acc_at : 0;
    if (s->acc >= 0) {
        s->val[s->acc] = v;
        s->known |= UINT64_C(1) << s->acc;
    }
    const unsigned at = s->acc >= 0 ? (unsigned)s->acc : s->k;
    s->added[at < UAM_BUS_PLAN_MAX ? at : UAM_BUS_PLAN_MAX - 1] += stall;
    s->stall += stall;
    cpu->cycles = end + s->stall;
    uam_cycle_moved(uam_cycle_of(cpu->clock));
}

/* The instruction ended (completed: not on a fault): at a boundary, or where a
 * continuation (ir.h, UAM_IMARK_CONT) begins, which is an instruction of its own on the bus
 * (the Z80's after EI or an ignored prefix) but no boundary: no interrupt is taken there,
 * so its end decides no poll (a change stays stamped for the continuation's end). */
static void step_finish(uam_cpu *cpu, bool boundary)
{
    uam_stepped *s = of(cpu);
    if (!s->active)
        return;
    s->active = false;
    /* the cycles the IR charged, without the stalls and steals (the walk below may take more) */
    const uint64_t n_ir = cpu->cycles - s->start - s->stall;
    for (;;) {
        replan(s);
        unsigned j = s->k;
        while (j < s->plan.n && !data(&s->plan.c[j]))
            j++;
        if (j >= s->plan.n)
            break;
        table_only(s, cpu, j);
    }
    /* the rest walked, not past the instruction's end (the core charged its cost: a table
     * longer than the IR is a disagreement, its cycles are not run) */
    for (unsigned i = s->k; i < s->plan.n && i < n_ir; i++)
        walk(s, cpu, i);
    if (n_ir != s->plan.n)
        tell(s, cpu, UAM_SD_CYCLES, s->plan.n, (int)n_ir, 0, false, 0);
    const uint64_t end = s->start + s->stall + n_ir;
    cpu->cycles = end;
    uam_cycle_moved(uam_cycle_of(cpu->clock));
    /* The poll: a rise stamped at or before the table's poll cycle is seen at this end,
     * a later one waits an instruction; the model's sample point decides it as
     * stamp + sample > end less what landed after the poll (bus_timing.c). The poll's
     * cycle moves by the stalls and steals taken at or before it. */
    uam_bus_hart *bt = &cpu->hart->exec->bt;
    if (boundary && bt->stamped && bt->sample && !cpu->waiting) {
        uint64_t before = 0;
        for (unsigned j = 0; j <= s->plan.poll && j < UAM_BUS_PLAN_MAX; j++)
            before += s->added[j];
        const uint64_t poll = s->start + before + s->plan.poll;
        const bool held = bt->stamp > poll,
                   model = bt->stamp + bt->sample + uam_bus_poll_late(cpu->hart->exec) > end;
        if (held != model) {
            tell(s, cpu, UAM_SD_SAMPLE, s->plan.poll, (int)(bt->stamp - s->start - s->stall), 0,
                 false, 0);
            if (s->mode == UAM_STEPPED_REFERENCE) {
                if (held)
                    bt->stamp = end;   /* held under the model's sample point too */
                else
                    bt->stamped = false;
            }
        }
    }
}

/* An answered call: what the instruction does to enter other software is not done, so no
 * cycle of the table is walked; its time is its cycles, all of them no access, and the timers
 * and steals due in them are the run loop's at the boundary, as on the fast path. */
void uam_stepped_answered(uam_hart *h)
{
    uam_stepped *s = h->stepped;
    if (!s->active)
        return;
    s->active = false;
    s->stats.answered++;
    replan(s);
    if (s->cost != s->plan.n)
        tell(s, h->cpu, UAM_SD_CYCLES, s->plan.n, (int)s->cost, 0, false, 0);
}

static void step_end(uam_cpu *cpu) { step_finish(cpu, true); }
/* A continuation's IMARK, before it charges its cost: the instruction before it ended. */
static void step_cont(uam_cpu *cpu) { step_finish(cpu, false); }

/* ---- the IR form ------------------------------------------------------------------ */

static uam_block_result stepped_block_ir(uam_cpu *cpu, const uam_block *blk,
                                         const uam_helper_table *helpers, uint64_t *t);

#define UAM_INTERP_CYCLES 1
#define UAM_INTERP_BUS 1
#define UAM_INTERP_STEPPED 1
#include "interp.c"

uam_block_result uam_interp_block_stepped(uam_cpu *cpu, const uam_block *blk,
                                          const uam_helper_table *helpers, uint64_t *t)
{
    const uam_block_result r = stepped_block_ir(cpu, blk, helpers, t);
    if (r.kind == UAM_BR_FAULT)
        of(cpu)->active = false;   /* not completed: nothing to compare */
    else
        step_end(cpu);
    return r;
}
