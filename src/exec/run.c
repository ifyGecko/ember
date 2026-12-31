/*
 * run.c - The hart run loop (uam/exec.h).
 *
 * Built twice: here for harts on the instruction clock, and by run_cycles.c with
 * UAM_RUN_CYCLES 1 for a hart on a cycle clock (REDESIGN 19.6), which compiles only the
 * run loop and what it calls (each public function but uam_run_harts is this unit's).
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "uam/exec.h"

#include "jit.h"
#include "spin.h"
#include "uam/hot.h"
#include "uam/link_route.h"

#ifndef UAM_RUN_CYCLES
#define UAM_RUN_CYCLES 0
#endif

/* The instruction clock's run loop and what it calls per block are the run's hot path
 * (hot.h); the cycle unit's copies stay where its object puts them. */
#if UAM_RUN_CYCLES
#define RUN_HOT
#else
#define RUN_HOT UAM_HOT("10_run")
#endif

#define DEFAULT_MAX_BLOCK_INSNS 32u
/* Without a host poll to bound it, the blocks native code may chain through before it
 * comes back to the run loop. Nothing a block does needs the bound (whatever the run loop
 * must act on stops the chain); a stop requested from a signal handler does, as native
 * code sees it only here. */
#define CHAIN_MAX 4096u

#if !UAM_RUN_CYCLES   /* the cycle unit (run_cycles.c) builds the run loop alone */
const char *uam_stop_reason_str(uam_stop_reason r)
{
    switch (r) {
    case UAM_STOP_NONE:       return "running";
    case UAM_STOP_REQUEST:    return "stop requested";
    case UAM_STOP_HALT:       return "halt";
    case UAM_STOP_DEBUG:      return "debug trap";
    case UAM_STOP_INSN_LIMIT: return "instruction limit reached";
    case UAM_STOP_DEADLOCK:   return "deadlock (waiting with no interrupt source)";
    case UAM_STOP_ERROR:      return "internal error";
    case UAM_STOP_FAULT_LOOP: return "fetch fault loop (exception handler not fetchable)";
    case UAM_STOP_HOOK:       return "stopped by a pc hook";
    case UAM_STOP_RESET:      return "reset requested (no reset handler)";
    case UAM_STOP_TIME_LIMIT: return "virtual time limit reached";
    case UAM_STOP_LIVELOCK:   return "livelock (timers keep firing, the hart never wakes)";
    case UAM_STOP_EXC_HOOK:   return "stopped by the exception observer";
    case UAM_STOP_IRQ_HOOK:   return "stopped by the interrupt observer";
    case UAM_STOP_GUARD:      return "guarded memory access";
    case UAM_STOP_UNMAPPED:   return "access to an unmapped address";
    }
    return "?";
}

const char *uam_exc_kind_str(uam_exc_kind k)
{
    switch (k) {
    case UAM_EXC_TRAP:             return "trap";
    case UAM_EXC_FETCH_FAULT:      return "fetch-fault";
    case UAM_EXC_LOAD_FAULT:       return "load-fault";
    case UAM_EXC_STORE_FAULT:      return "store-fault";
    case UAM_EXC_LOAD_MISALIGNED:  return "load-misaligned";
    case UAM_EXC_STORE_MISALIGNED: return "store-misaligned";
    case UAM_EXC_SYSREG:           return "sysreg";
    case UAM_EXC_HELPER:           return "helper";
    case UAM_EXC_FETCH_XLATE:      return "fetch-xlate";
    case UAM_EXC_LOAD_XLATE:       return "load-xlate";
    case UAM_EXC_STORE_XLATE:      return "store-xlate";
    }
    return "?";
}
#endif

/* uam_tcache_page_fn: the physical page a block at pc fetches its page i from now (the
 * first instruction's page, and the next page for a block that crosses into it). */
RUN_HOT
static bool block_page(void *ctx, uint64_t pc, unsigned i, uint64_t *page, uint8_t *scope)
{
    uam_exec *x = ctx;
    uam_cpu *cpu = x->cpu;
    uint64_t va = pc & ~uam_isa_pc_state_bits(cpu->isa);
    uint64_t v = i == 0 ? va : (va & UAM_PAGE_MASK) + UAM_PAGE_SIZE;
    uam_xlate xl = { 0 };
    uam_status st = cpu->isa->translate(cpu, v, UAM_XLATE_FETCH, &xl);
    if (!xl.fixed && !xl.regs_only)
        cpu->xlate_tables = true;
    *page = xl.paddr & UAM_PAGE_MASK;
    *scope = cpu->dtlb_scope && !xl.fixed ? xl.scope : 0;
    return st == UAM_OK;
}

/* Bus code-write subscriber: the running block may just have overwritten its own code,
 * or the map changed under it, and blocks on that page are stale (so are JIT links into
 * them). */
static void on_code_write(void *ctx, uint64_t page)
{
    (void)page;
    uam_exec *x = ctx;
    x->tc.gen++;
    uam_cpu_request_exit(x->cpu);
}

#if !UAM_RUN_CYCLES
uam_status uam_exec_init(uam_exec *x, uam_cpu *cpu, uam_sched *sched)
{
    memset(x, 0, sizeof(*x));
    x->cpu = cpu;
    x->sched = sched;
    x->max_block_insns = DEFAULT_MAX_BLOCK_INSNS;
    x->verify = true;
    x->optimize = true;
    x->chain = true;
    x->trace_out = stderr;
    uam_builder_init(&x->b, cpu->isa->addr_width);
    uam_status st = uam_tcache_init(&x->tc, cpu->bus);
    x->tc.page_of = cpu->isa->translate ? block_page : NULL;
    x->tc.page_ctx = x;
    x->tc.cpu = cpu;
    cpu->code_cache = &x->tc;   /* what uam_cpu_xlate_changed_page asks */
    /* Every executor on the bus hears of code writes and map changes. */
    if (st == UAM_OK && (st = uam_bus_add_code_write_hook(cpu->bus, on_code_write, x)) != UAM_OK)
        uam_tcache_fini(&x->tc);
    return st;
}

uam_status uam_exec_set_bus(uam_exec *x, uam_bus *bus)
{
    uam_cpu *cpu = x->cpu;
    if (cpu->bus == bus)
        return UAM_OK;
    uam_status st = uam_bus_add_code_write_hook(bus, on_code_write, x);
    if (st != UAM_OK)
        return st;
    uam_bus_remove_code_write_hook(cpu->bus, on_code_write, x);
    cpu->bus = bus;
    x->tc.bus = bus;
    uam_exec_flush(x);   /* what was translated was checked against the other bus */
    uam_cpu_dtlb_flush(cpu);
    x->seen_dgen = bus->direct_gen;
    x->seen_wgen = bus->write_gen;
    return UAM_OK;
}

void uam_exec_fini(uam_exec *x)
{
    uam_bus_remove_code_write_hook(x->cpu->bus, on_code_write, x);
    if (x->cpu->code_cache == &x->tc)
        x->cpu->code_cache = NULL;
    uam_jit_destroy(x->jit);
    x->jit = NULL;
    uam_tcache_fini(&x->tc);
    uam_builder_free(&x->b);
    free(x->temps);
    x->temps = NULL;
    free(x->hist);
    x->hist = NULL;
    x->hist_cap = x->hist_n = x->hist_pos = 0;
    free(x->hooks);
    x->hooks = NULL;
    x->n_hooks = x->cap_hooks = 0;
    free(x->passes);
    x->passes = NULL;
    x->n_passes = x->cap_passes = 0;
    uam_cov_pass_destroy(x->cov_pass);
    x->cov_pass = NULL;
    x->cpu->cov = NULL;
    uam_cmp_pass_destroy(x->cmp_pass);
    x->cmp_pass = NULL;
    x->cmp_state = NULL;
    uam_frame_pass_destroy(x->frame_pass);
    x->frame_pass = NULL;
    x->cpu->frames = NULL;
    x->cpu->cmp = NULL;
    uam_subs_free(&x->exc_hooks);
    uam_subs_free(&x->irq_hooks);
    uam_subs_free(&x->call_subs);
    uam_subs_free(&x->cpu->obs);   /* the processor's observers are added through it */
}

void uam_exec_flush(uam_exec *x)
{
    uam_tcache_flush(&x->tc);
    if (!x->run || !x->run->in_run)
        uam_tcache_reap(&x->tc);   /* no block of x is running */
}

void uam_exec_set_helper_calls(uam_exec *x, uint64_t *counts)
{
    if (x->jit)   /* a JIT made later reads them from the hart */
        uam_jit_set_helper_calls(x->jit, counts);
}

bool uam_exec_set_jit(uam_exec *x, bool on)
{
    if (on == x->use_jit)
        return on;
    if (on && !x->jit)
        x->jit = uam_jit_create(x);
    x->use_jit = on && x->jit != NULL;
    if (x->use_jit) {
        uam_cpu_dtlb_flush(x->cpu);
        x->seen_dgen = x->cpu->bus->direct_gen;
        x->seen_wgen = x->cpu->bus->write_gen;
    }
    uam_exec_flush(x);   /* recompile everything through the new backend */
    return x->use_jit;
}
#endif

/* ---- the run state ------------------------------------------------------- */

/* What the clock counts while no hart runs: nothing. */
static const uint64_t standing_still;

/* Point the clock at `count` without moving it: now = *count + idle. */
static void clock_on(uam_sched *s, const uint64_t *count)
{
    uint64_t now = uam_sched_now(s);
    s->icount = count;
    s->idle = now - *count;   /* modulo 2^64 */
}

#if !UAM_RUN_CYCLES
/* Hart `cpu` runs next: the clock counts its instructions; NULL: none runs, the
 * clock stands still. */
static void run_on(uam_run *r, uam_cpu *cpu)
{
    clock_on(r->sched, cpu ? &cpu->icount : &standing_still);
    r->running = cpu;
}
#else
/* Hart `cpu`, on a cycle clock, runs next: the timeline follows its time (run_cycles.c);
 * NULL: none runs, the clock stands still. */
static void run_on(uam_run *r, uam_cpu *cpu)
{
    if (cpu)
        cycles_on(r, cpu);
    else
        clock_on(r->sched, &standing_still);
    r->running = cpu;
}
#endif

#if !UAM_RUN_CYCLES
void uam_run_init(uam_run *r, uam_sched *sched)
{
    memset(r, 0, sizeof(*r));
    r->sched = sched;
    r->host.poll_interval = 1024;
    r->max_stall = UAM_DEFAULT_MAX_STALL;
    sched->idle = sched->icount ? uam_sched_now(sched) : 0;
    sched->icount = &standing_still;
}

void uam_run_set_now(uam_run *r, uint64_t now)
{
    const uint64_t *count = r->running ? &r->running->icount : &standing_still;
    r->sched->icount = count;
    r->sched->idle = now - *count;   /* modulo 2^64 */
}

void uam_run_fini(uam_run *r)
{
    free(r->harts);
    r->harts = NULL;
    r->n_harts = 0;
}

uam_status uam_run_add(uam_run *r, uam_exec *x)
{
    uam_exec **h = realloc(r->harts, sizeof(*h) * (r->n_harts + 1));
    if (!h)
        return UAM_ERR_NOMEM;
    r->harts = h;
    h[r->n_harts++] = x;
    x->run = r;
    return UAM_OK;
}

/* A signal handler may store it: only a lock-free atomic is safe there. */
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "uam_run.stop_request is lock-free");

void uam_run_stop(uam_run *r, int64_t status)
{
    r->stop_status = status;
    /* release: whoever sees the request with acquire sees the status (exec.h) */
    atomic_store_explicit(&r->stop_request, true, memory_order_release);
    uam_cpu *cpu = r->running;
    if (cpu)
        uam_cpu_request_exit(cpu);
}

void uam_exec_request_stop_at_fault(uam_exec *x, uint64_t *pc_out, uam_stop_reason why)
{
    x->fault_stop = true;
    x->fault_stop_pc = pc_out;
    x->fault_stop_why = why;
    uam_cpu_request_exit(x->cpu);   /* an absorbed failure: stop at the next boundary */
}

void uam_exec_request_fault_stop(uam_exec *x, uint64_t *pc_out)
{
    uam_exec_request_stop_at_fault(x, pc_out, UAM_STOP_GUARD);
}
#endif

/* ---- execution history ------------------------------------------------- */

#if !UAM_RUN_CYCLES
uam_status uam_exec_set_history(uam_exec *x, uint32_t n)
{
    uam_hist_entry *h = NULL;
    if (n && !(h = calloc(n, sizeof(*h))))
        return UAM_ERR_NOMEM;
    free(x->hist);
    x->hist = h;
    x->hist_cap = n;
    x->hist_n = x->hist_pos = 0;
    return UAM_OK;
}

void uam_exec_history_clear(uam_exec *x)
{
    x->hist_n = x->hist_pos = 0;
}
#endif

static void hist_add(uam_exec *x, uam_hist_kind kind, uam_exc_kind exc, uint64_t pc, uint64_t a,
                     uint64_t b)
{
    x->hist[x->hist_pos] = (uam_hist_entry){ .kind = kind, .exc = exc, .pc = pc,
                                             .icount = x->cpu->icount, .a = a, .b = b };
    x->hist_pos = x->hist_pos + 1 == x->hist_cap ? 0 : x->hist_pos + 1;
    if (x->hist_n < x->hist_cap)
        x->hist_n++;
}

#if !UAM_RUN_CYCLES
size_t uam_exec_history(const uam_exec *x, uam_hist_entry *out, size_t max)
{
    size_t n = x->hist_n < max ? x->hist_n : max;
    /* the oldest of the newest n */
    uint32_t start = (x->hist_pos + x->hist_cap - (uint32_t)n) % (x->hist_cap ? x->hist_cap : 1);
    for (size_t i = 0; i < n; i++)
        out[i] = x->hist[(start + i) % x->hist_cap];
    return n;
}
#endif

/* The name a trace gives a processor: its hart's, "cpuN" for one of no hart. */
static const char *cpu_name(const uam_cpu *cpu, char *buf, size_t n)
{
    const uam_brick *b = uam_cpu_brick(cpu);
    if (b)
        return b->name;
    snprintf(buf, n, "cpu%u", cpu->index);
    return buf;
}

#if !UAM_RUN_CYCLES
void uam_exec_history_print(const uam_exec *x, FILE *out, const char *prefix)
{
    if (!x->hist)
        return;
    char buf[24];
    fprintf(out, "%s%s: the last %u events before the stop (oldest first):\n", prefix,
            cpu_name(x->cpu, buf, sizeof(buf)), x->hist_n);
    for (uint32_t i = 0; i < x->hist_n; i++) {
        const uam_hist_entry *e = &x->hist[(x->hist_pos + x->hist_cap - x->hist_n + i) % x->hist_cap];
        switch (e->kind) {
        case UAM_HIST_BLOCK:
            fprintf(out, "%s  blk 0x%llx icount=%llu\n", prefix, (unsigned long long)e->pc,
                    (unsigned long long)e->icount);
            break;
        case UAM_HIST_EXC:
            fprintf(out, "%s  exc %s pc=0x%llx cause=0x%llx tval=0x%llx icount=%llu\n", prefix,
                    uam_exc_kind_str(e->exc), (unsigned long long)e->pc, (unsigned long long)e->a,
                    (unsigned long long)e->b, (unsigned long long)e->icount);
            break;
        case UAM_HIST_IRQ:
            fprintf(out, "%s  irq handler 0x%llx from pc=0x%llx lines=0x%llx icount=%llu\n", prefix,
                    (unsigned long long)e->pc, (unsigned long long)e->a, (unsigned long long)e->b,
                    (unsigned long long)e->icount);
            break;
        }
    }
}
#endif

/* A requested fault stop (uam_exec_request_fault_stop): at the faulting instruction
 * when the block raised `exc`, else where the block left the processor. */
static uam_stop_reason fault_stopped(uam_exec *x, const uam_exception *exc)
{
    if (exc)
        x->cpu->pc = (exc->flags & UAM_EXC_F_CONT) ? exc->parent_pc : exc->pc;
    if (x->fault_stop_pc)
        *x->fault_stop_pc = x->cpu->pc;
    x->fault_stop = false;
    x->fault_stop_pc = NULL;
    return x->fault_stop_why;
}

#if !UAM_RUN_CYCLES
void uam_exec_request_call(uam_exec *x, uam_pc_hook_fn fn, void *ctx)
{
    uam_cpu_request_exit(x->cpu);
    for (uint32_t i = 0; i < x->n_calls; i++)
        if (x->calls[i].fn == fn && x->calls[i].ctx == ctx)
            return;
    if (x->n_calls == UAM_EXEC_MAX_CALLS)
        x->n_calls--;
    x->calls[x->n_calls++] = (uam_pc_hook){ .fn = fn, .ctx = ctx };
}

void uam_exec_cancel_call(uam_exec *x, uam_pc_hook_fn fn, void *ctx)
{
    for (uint32_t i = 0; i < x->n_calls; i++) {
        if (x->calls[i].fn != fn || x->calls[i].ctx != ctx)
            continue;
        memmove(&x->calls[i], &x->calls[i + 1], sizeof(x->calls[0]) * (x->n_calls - i - 1));
        x->n_calls--;
        return;
    }
}
#endif

/* The requested calls (uam_exec_request_call), between blocks. True: a callee stops the run. */
static bool called(uam_exec *x)
{
    uam_pc_hook calls[UAM_EXEC_MAX_CALLS];
    const uint32_t n = x->n_calls;
    bool stop = false;
    memcpy(calls, x->calls, sizeof(calls[0]) * n);
    x->n_calls = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (calls[i].fn(calls[i].ctx, x->cpu, x->cpu->pc) == UAM_HOOK_STOP) {
            stop = true;
            x->run->hook_stops++;
        }
    }
    uam_cpu_regs_written(x->cpu);   /* a callee's register writes: the keys (cpu.h) */
    return stop;
}

#if !UAM_RUN_CYCLES
void uam_run_request_reset(uam_run *r, uam_reset_kind kind)
{
    /* The kind kept is the widest requested in the same window: a system reset subsumes
     * the others; a CPU reset is kept over a domain reset, and the machine's handler
     * performs the domains requested beside it (machine.c). The kinds are numbered
     * widest first. */
    if (!r->reset_request || kind < r->reset_kind)
        r->reset_kind = kind;
    r->reset_request = true;
    uam_cpu *cpu = r->running;
    if (cpu)
        uam_cpu_request_exit(cpu);
}

void uam_run_set_reset_handler(uam_run *r, uam_reset_fn fn, void *ctx)
{
    r->reset_fn = fn;
    r->reset_ctx = ctx;
}

void uam_run_set_host(uam_run *r, const uam_run_host *host)
{
    if (host)
        r->host = *host;
    else
        memset(&r->host, 0, sizeof(r->host));
    if (!r->host.poll_interval)
        r->host.poll_interval = 1024;
}
#endif

/* ---- PC hooks ---------------------------------------------------------- */

#if !UAM_RUN_CYCLES
static unsigned hook_bit(uint64_t pc)
{
    return (unsigned)(((pc >> 1) * UINT64_C(0x9E3779B97F4A7C15)) >> 54); /* 0..1023 */
}

bool uam_exec_has_pc_hook(const uam_exec *x, uint64_t pc)
{
    if (!x->n_hooks)
        return false;
    unsigned b = hook_bit(pc);
    if (!(x->hook_filter[b >> 6] & (UINT64_C(1) << (b & 63))))
        return false;
    for (uint32_t i = 0; i < x->n_hooks; i++)
        if (x->hooks[i].pc == pc)
            return true;
    return false;
}

static void rebuild_hook_filter(uam_exec *x)
{
    memset(x->hook_filter, 0, sizeof(x->hook_filter));
    for (uint32_t i = 0; i < x->n_hooks; i++) {
        unsigned b = hook_bit(x->hooks[i].pc);
        x->hook_filter[b >> 6] |= UINT64_C(1) << (b & 63);
    }
}

uam_status uam_exec_add_pc_hook(uam_exec *x, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    if (!fn)
        return UAM_ERR_INVALID;
    if (x->n_hooks == x->cap_hooks) {
        uint32_t ncap = x->cap_hooks ? x->cap_hooks * 2 : 8;
        uam_pc_hook *nh = realloc(x->hooks, sizeof(*nh) * ncap);
        if (!nh)
            return UAM_ERR_NOMEM;
        x->hooks = nh;
        x->cap_hooks = ncap;
    }
    x->hooks[x->n_hooks++] = (uam_pc_hook){ .pc = pc, .fn = fn, .ctx = ctx };
    rebuild_hook_filter(x);
    uam_exec_flush(x);  /* blocks must now end before pc */
    uam_cpu_request_exit(x->cpu);
    return UAM_OK;
}

bool uam_exec_remove_pc_hook(uam_exec *x, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    for (uint32_t i = 0; i < x->n_hooks; i++) {
        uam_pc_hook *h = &x->hooks[i];
        if (h->pc == pc && h->fn == fn && h->ctx == ctx) {
            memmove(h, h + 1, sizeof(*h) * (x->n_hooks - i - 1));
            x->n_hooks--;
            rebuild_hook_filter(x);
            uam_exec_flush(x);
            return true;
        }
    }
    return false;
}

/* ---- IR passes ---------------------------------------------------------- */

uam_status uam_exec_add_pass(uam_exec *x, const uam_pass *p)
{
    if (!p || !p->run)
        return UAM_ERR_INVALID;
    for (uint32_t i = 0; i < x->n_passes; i++)
        if (x->passes[i] == p)
            return UAM_ERR_INVALID;
    if (uam_fit_pass(x->cpu, p) != UAM_OK)
        return UAM_ERR_INVALID;
    if (x->n_passes == x->cap_passes) {
        uint32_t ncap = x->cap_passes ? x->cap_passes * 2 : 4;
        const uam_pass **np = realloc(x->passes, sizeof(*np) * ncap);
        if (!np)
            return UAM_ERR_NOMEM;
        x->passes = np;
        x->cap_passes = ncap;
    }
    x->passes[x->n_passes++] = p;
    uam_exec_flush(x);   /* every block must go through the new pass */
    uam_cpu_request_exit(x->cpu);
    return UAM_OK;
}

bool uam_exec_remove_pass(uam_exec *x, const uam_pass *p)
{
    for (uint32_t i = 0; i < x->n_passes; i++) {
        if (x->passes[i] == p) {
            memmove(&x->passes[i], &x->passes[i + 1], sizeof(*x->passes) * (x->n_passes - i - 1));
            x->n_passes--;
            uam_exec_flush(x);
            uam_cpu_request_exit(x->cpu);
            return true;
        }
    }
    return false;
}
#endif

/* Run the registered passes over a new block. A pass may only insert ops, so the guest
 * instruction count must survive it; the block is verified after each pass. */
static uam_status run_passes(uam_exec *x, uam_block *blk)
{
    const uam_isa *isa = x->cpu->isa;
    for (uint32_t i = 0; i < x->n_passes; i++) {
        const uam_pass *p = x->passes[i];
        const uint32_t n_guest = blk->n_guest;
        uam_status st = p->run(p->ctx, blk);
        if (st != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "exec", "pass '%s' failed on the block at 0x%llx: %s",
                    p->name, (unsigned long long)blk->guest_pc, uam_status_str(st));
            return st;
        }
        char err[256] = "";
        bool ok = blk->n_guest == n_guest;
        if (!ok)
            snprintf(err, sizeof(err), "guest instruction count changed (%u -> %u)",
                     n_guest, blk->n_guest);
        if (ok && x->verify) {
            uam_verify_ctx vc = { .regfile_size = isa->regfile_size + isa->regfile_scratch, .helpers = &isa->helpers,
                                  .max_guest_insns = x->max_block_insns,
                                  .profiles = isa->profiles, .bus = x->b.bus };
            ok = uam_verify(blk, &vc, err, sizeof(err));
        }
        if (!ok) {
            uam_print_ctx pc_ctx = { .regs = isa->regs, .n_regs = isa->n_regs,
                                     .helpers = &isa->helpers };
            uam_log(UAM_LOG_ERROR, "exec", "pass '%s' produced an invalid block at 0x%llx: %s",
                    p->name, (unsigned long long)blk->guest_pc, err);
            uam_print_block(stderr, blk, &pc_ctx);
            return UAM_ERR_INVALID;
        }
    }
    return UAM_OK;
}

/* Mark the IMARKs of hooked instructions so the block stops before them. A hooked
 * continuation (UAM_IMARK_CONT) is one the ISA could not end the block before
 * (uam_lift_ctx.hooked): the hook would never fire there, so translation fails. */
static uam_status mark_hooked_imarks(uam_exec *x, uam_block *blk)
{
    uint64_t group = blk->guest_pc;   /* the instruction the current continuation group began at */
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        uam_insn *in = &blk->insn[i];
        if (in->op != UAM_OP_IMARK)
            continue;
        uint64_t pc = blk->imm[uam_ref_index(in->a)];
        if (!(in->flags & UAM_IMARK_CONT))
            group = pc;
        if (i == 0 || !uam_exec_has_pc_hook(x, pc))
            continue;
        if (in->flags & UAM_IMARK_CONT) {
            uam_log(UAM_LOG_ERROR, "exec", "a pc hook at 0x%llx is on an instruction that "
                    "continues the one before it (%s cannot stop between the two): hook 0x%llx "
                    "instead", (unsigned long long)pc, x->cpu->isa->name,
                    (unsigned long long)group);
            return UAM_ERR_INVALID;
        }
        in->flags |= UAM_IMARK_BREAK;
    }
    return UAM_OK;
}

/* Run the hooks registered for cpu->pc. Returns true to stop. */
static bool run_hooks(uam_exec *x)
{
    uam_cpu *cpu = x->cpu;
    const uint64_t pc = cpu->pc;
    x->hook_fired = true;
    x->hook_fired_pc = pc;
    x->hook_fired_icount = cpu->icount;
    bool stop = false;
    /* Iterate by index: a hook may add or remove hooks. */
    for (uint32_t i = 0; i < x->n_hooks && cpu->pc == pc; i++) {
        if (x->hooks[i].pc != pc)
            continue;
        x->stats.hooks++;
        if (x->hooks[i].fn(x->hooks[i].ctx, cpu, pc) == UAM_HOOK_STOP) {
            stop = true;
            x->run->hook_stops++;
        }
    }
    return stop;
}

/* ---- translation ------------------------------------------------------- */

/* Per-translation fetch bookkeeping (uam_lift_ctx.core). */
typedef struct lift_core {
    uam_exec *x;
    bool      mapped;     /* some code came through a non-fixed mapping */
    uint8_t   shift;      /* the largest uam_xlate.page_shift of those */
    bool      partial;    /* some came through an answer for a part of a page */
    uint64_t  fault_addr; /* first failing fetch address */
    uam_status fault_st;  /* its status (UAM_ERR_FAULT / UAM_ERR_XLATE) */
    uint32_t  fault_xf;   /* its translation fault sub-cause */
} lift_core;

static uam_status fetch_xlate(lift_core *lc, uint64_t addr, uint64_t *pa)
{
    uam_cpu *cpu = lc->x->cpu;
    if (!cpu->isa->translate) {
        *pa = addr;
        return UAM_OK;
    }
    uam_xlate xl = { 0 };
    uam_status st = cpu->isa->translate(cpu, addr, UAM_XLATE_FETCH, &xl);
    if (!xl.fixed && !xl.regs_only)
        cpu->xlate_tables = true;
    if (st != UAM_OK) {
        if (lc->fault_st == UAM_OK) {
            lc->fault_st = st;
            lc->fault_addr = addr;
            lc->fault_xf = xl.fault;
        }
        return st;
    }
    lc->mapped |= !xl.fixed;
    lc->partial |= uam_page_partial(xl.page_shift);
    if (!xl.fixed && xl.page_shift > lc->shift)
        lc->shift = xl.page_shift;
    *pa = xl.paddr;
    return UAM_OK;
}

/* uam_lift_ctx.hooked: set only while the executor has hooks. */
static bool lift_hooked(uam_lift_ctx *lc, uint64_t pc)
{
    return uam_exec_has_pc_hook(((lift_core *)lc->core)->x, pc);
}

static uam_status lift_fetch(uam_lift_ctx *lc, uint64_t addr, unsigned size, uint64_t *val)
{
    lift_core *core = lc->core;
    uam_exec *x = core->x;
    uint64_t pa0, pa1;
    /* Translate both ends of the access when they lie on different pages; code
     * pages are tracked physically so that self-modifying-code invalidation
     * (which sees physical stores) and instruction fetch agree. */
    uam_status st = fetch_xlate(core, addr, &pa0);
    pa1 = pa0 + size - 1;
    if (st == UAM_OK && ((addr ^ (addr + size - 1)) & UAM_PAGE_MASK))
        st = fetch_xlate(core, addr + size - 1, &pa1);
    if (st != UAM_OK)
        return UAM_ERR_FAULT;
    if (!uam_builder_add_page(lc->b, pa0 & UAM_PAGE_MASK)
        || !uam_builder_add_page(lc->b, pa1 & UAM_PAGE_MASK))
        return UAM_ERR_INVALID;
    st = uam_bus_read(x->cpu->bus, pa0, size, x->cpu->fetch_endian | UAM_ACC_FETCH, val);
    if (st != UAM_OK && core->fault_st == UAM_OK) {
        core->fault_st = UAM_ERR_FAULT;
        core->fault_addr = addr;
    }
    return st == UAM_OK ? UAM_OK : UAM_ERR_FAULT;
}

static uam_print_ctx print_ctx(const uam_isa *isa)
{
    return (uam_print_ctx){ .regs = isa->regs, .n_regs = isa->n_regs, .helpers = &isa->helpers };
}

/* mark_block_code for a block fetched through answers for parts of a page: where a byte
 * lies in its frame does not follow from its address, so each instruction is translated
 * again, part by part. */
static __attribute__((cold, noinline)) void mark_partial_code(uam_cpu *cpu, const uam_block *blk)
{
    const uint64_t state_bits = uam_isa_pc_state_bits(cpu->isa);
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        const uam_insn *in = &blk->insn[i];
        if (in->op != UAM_OP_IMARK || !uam_ref_is_imm(in->a))
            continue;
        uint64_t va = blk->imm[uam_ref_index(in->a)] & ~state_bits;
        for (uint64_t left = in->aux; left;) {
            uam_xlate xl = { 0 };
            if (cpu->isa->translate(cpu, va, UAM_XLATE_FETCH, &xl) != UAM_OK) {
                for (uint32_t k = 0; k < blk->n_pages; k++)   /* (it was fetched just now) */
                    uam_bus_mark_code(cpu->bus, blk->page[k]);
                return;
            }
            const uint64_t room = uam_page_room(va, xl.page_shift), n = left < room ? left : room;
            uam_bus_mark_code_range(cpu->bus, xl.paddr, n);
            va += n;
            left -= n;
        }
    }
}

/* Translate the block at pc. On failure returns NULL and sets *st; a fetch
 * fault on the first instruction is described in *exc. */
/*
 * Mark the bytes a block was translated from as code, so that only writes to
 * them (at the bus's 64-byte line granularity) drop it. The guest bytes run
 * contiguously from the first IMARK's pc (less the ISA's pc state bits) to the end
 * of the last instruction; they lie on page[0] and, past its end, page[1].
 * Anything else marks the whole pages.
 */
static void mark_block_code(uam_bus *bus, const uam_block *blk, uint64_t state_bits)
{
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        const uam_insn *in = &blk->insn[i];
        if (in->op != UAM_OP_IMARK || !uam_ref_is_imm(in->a))
            continue;
        uint64_t pc = blk->imm[uam_ref_index(in->a)] & ~state_bits;
        if (pc < lo) lo = pc;
        if (pc + in->aux > hi) hi = pc + in->aux;
    }
    uint64_t first_room = lo == UINT64_MAX ? 0 : UAM_PAGE_SIZE - (lo & (UAM_PAGE_SIZE - 1));
    if (lo == UINT64_MAX || hi <= lo || blk->n_pages == 0 ||
        (blk->n_pages == 1 && hi - lo > first_room) ||
        (blk->n_pages == 2 && hi - lo <= first_room)) {
        for (uint32_t i = 0; i < blk->n_pages; i++)
            uam_bus_mark_code(bus, blk->page[i]);
        return;
    }
    uint64_t len = hi - lo, n0 = len < first_room ? len : first_room;
    uam_bus_mark_code_range(bus, blk->page[0] + (lo & (UAM_PAGE_SIZE - 1)), n0);
    if (blk->n_pages == 2)
        uam_bus_mark_code_range(bus, blk->page[1], len - n0);
}

static uam_block *translate(uam_exec *x, uint64_t pc, uam_status *st, uam_exception *exc)
{
    uam_cpu *cpu = x->cpu;
    const uam_isa *isa = cpu->isa;

    uam_builder_begin(&x->b, pc);
    lift_core core = { .x = x, .fault_st = UAM_OK };
    uam_lift_ctx lc = { .cpu = cpu, .b = &x->b, .pc = pc,
                        .max_insns = x->max_block_insns, .fetch = lift_fetch, .core = &core,
                        .hooked = x->n_hooks ? lift_hooked : NULL,
                        .calls = x->call_on };
    *st = isa->lift(&lc);
    if (*st != UAM_OK) {
        if (*st == UAM_ERR_FAULT) {
            bool xl = core.fault_st == UAM_ERR_XLATE;
            *exc = (uam_exception){ .kind = xl ? UAM_EXC_FETCH_XLATE : UAM_EXC_FETCH_FAULT,
                                    .pc = pc, .parent_pc = pc,
                                    .cause = core.fault_xf,   /* 0 for a bus fault */
                                    .tval = core.fault_st != UAM_OK ? core.fault_addr : pc };
        }
        return NULL;
    }

    uam_block *blk = uam_builder_finish(&x->b);
    if (!blk) {
        *st = UAM_ERR_NOMEM;
        return NULL;
    }
    blk->page_shift = core.shift;
    x->stats.ir_ops_lifted += blk->n_insn;
    if (__builtin_expect(core.partial, 0))
        mark_partial_code(cpu, blk);
    else
        mark_block_code(cpu->bus, blk, uam_isa_pc_state_bits(cpu->isa));
    for (uint32_t i = 0; i < blk->n_pages; i++)
        blk->page_gen[i] = uam_bus_page_gen(cpu->bus, blk->page[i]);
    /* A page that just became a code page must lose its JIT data-TLB write entry before
     * this block runs, or a store to it (the block's own page, say) takes the inline
     * path past the code-write hook: no invalidation, and the block is not ended. */
    if (x->jit && cpu->bus->direct_gen != x->seen_dgen) {
        uam_cpu_dtlb_flush(cpu);
        x->seen_dgen = cpu->bus->direct_gen;
        x->seen_wgen = cpu->bus->write_gen;
    }

    uam_print_ctx pc_ctx = print_ctx(isa);
    if (x->verify) {
        char err[256];
        uam_verify_ctx vc = { .regfile_size = isa->regfile_size + isa->regfile_scratch, .helpers = &isa->helpers,
                              .max_guest_insns = x->max_block_insns,
                              .profiles = isa->profiles, .bus = x->b.bus };
        if (!uam_verify(blk, &vc, err, sizeof(err))) {
            uam_log(UAM_LOG_ERROR, "exec", "lifter produced an invalid block at 0x%llx: %s",
                    (unsigned long long)pc, err);
            uam_print_block(stderr, blk, &pc_ctx);
            uam_block_free(blk);
            *st = UAM_ERR_INVALID;
            return NULL;
        }
    }
    if (x->optimize) {
        if (!uam_optimize(blk)) {
            uam_block_free(blk);
            *st = UAM_ERR_NOMEM;
            return NULL;
        }
        if (x->verify) {
            char err[256];
            uam_verify_ctx vc = { .regfile_size = isa->regfile_size + isa->regfile_scratch, .helpers = &isa->helpers,
                                  .max_guest_insns = x->max_block_insns,
                                  .profiles = isa->profiles, .bus = x->b.bus };
            if (!uam_verify(blk, &vc, err, sizeof(err))) {
                uam_log(UAM_LOG_ERROR, "exec", "optimizer produced an invalid block at 0x%llx: %s",
                        (unsigned long long)pc, err);
                uam_print_block(stderr, blk, &pc_ctx);
                uam_block_free(blk);
                *st = UAM_ERR_INVALID;
                return NULL;
            }
        }
    }
    if (x->n_passes) {
        *st = run_passes(x, blk);
        if (*st != UAM_OK) {
            uam_block_free(blk);
            return NULL;
        }
    }
    if (x->n_hooks && (*st = mark_hooked_imarks(x, blk)) != UAM_OK) {
        uam_block_free(blk);
        return NULL;
    }
    x->stats.ir_ops_final += blk->n_insn;
    /* A block with a PC hook on a non-first instruction is broken at that IMARK and
     * must stop there; the JIT honours UAM_IMARK_BREAK, so it can still run it. */
    if (x->use_jit && x->jit) {
        if (!uam_jit_compile(x->jit, blk)) {
            uam_block_free(blk);
            *st = UAM_ERR_NOMEM;
            return NULL;
        }
        if (blk->backend == UAM_JIT_INTERP) x->stats.blocks_interp++; else x->stats.blocks_compiled++;
    }
    if (x->trace & UAM_TRACE_IR)
        uam_print_block(x->trace_out, blk, &pc_ctx);

    if (blk->n_temp > x->temps_cap) {
        uint32_t ncap = blk->n_temp * 2;
        uint64_t *nt = realloc(x->temps, sizeof(uint64_t) * ncap);
        if (!nt) {
            uam_block_free(blk);
            *st = UAM_ERR_NOMEM;
            return NULL;
        }
        x->temps = nt;
        x->temps_cap = ncap;
    }
    /* A fetch that failed during the lift (the block stops short of it, or raises the
     * fault itself) also depends on the current mappings, of a page it was not fetched
     * from: such a block is not revalidated, and any change of a mapping drops it. Nor is
     * one fetched through a part of a page, which its pages' addresses do not tell. */
    *st = uam_tcache_insert_ex(&x->tc, blk, cpu->priv, core.mapped || core.fault_st != UAM_OK,
                               cpu->xlate_gen, core.fault_st == UAM_OK && !core.partial);
    if (*st != UAM_OK) {
        uam_block_free(blk);
        return NULL;
    }
    x->stats.blocks_translated++;
    return blk;
}

/* ---- run loop ---------------------------------------------------------- */

/* --trace exc (exceptions, interrupt entries, resets): from trace_after on. */
static bool trace_event(const uam_exec *x)
{
    return (x->trace & UAM_TRACE_EXC) && x->cpu->icount >= x->trace_after;
}

/* End a trace line: the hart, when it is not the machine's first, as every trace marks it. */
static void trace_cpu_end(FILE *out, const uam_cpu *cpu)
{
    char buf[24];
    if (cpu->index)
        fprintf(out, " hart=%s", cpu_name(cpu, buf, sizeof(buf)));
    fputc('\n', out);
}

/* Every exception observer, in order; a stop from any stops the run (exec.h). */
static uam_hook_action exc_hooks_call(uam_exec *x, const uam_exception *exc)
{
    uam_subs *s = &x->exc_hooks;
    uam_hook_action act = UAM_HOOK_CONTINUE;
    const uint32_t n = uam_subs_begin(s);
    uam_sub e;
    for (uint32_t i = 0; i < n; i++)
        if (uam_subs_at(s, i, &e) && ((uam_exc_hook_fn)e.fn)(e.ctx, x->cpu, exc) == UAM_HOOK_STOP)
            act = UAM_HOOK_STOP;
    uam_subs_end(s);
    return act;
}

/* Every interrupt observer, in order; a stop from any stops the run (exec.h). */
static uam_hook_action irq_hooks_call(uam_exec *x, uam_cpu *cpu, const uam_interrupt *irq)
{
    uam_subs *s = &x->irq_hooks;
    uam_hook_action act = UAM_HOOK_CONTINUE;
    const uint32_t n = uam_subs_begin(s);
    uam_sub e;
    for (uint32_t i = 0; i < n; i++)
        if (uam_subs_at(s, i, &e) && ((uam_irq_hook_fn)e.fn)(e.ctx, cpu, irq) == UAM_HOOK_STOP)
            act = UAM_HOOK_STOP;
    uam_subs_end(s);
    return act;
}

/* Take a synchronous exception. Returns false if the observer stopped the run
 * instead (the exception is not delivered; cpu->pc is where it would restart). */
static bool deliver(uam_exec *x, const uam_exception *exc)
{
    /* A call an instrument answers is no exception (call.c): before anyone sees one. */
    if (__builtin_expect(x->call_on, 0) && uam_exec_offer_call(x, exc))
        return true;
    if (trace_event(x)) {
        flockfile(x->trace_out);   /* the line whole beside another thread's */
        fprintf(x->trace_out, "exc: kind=%d (%s) pc=0x%llx cause=0x%llx tval=0x%llx icount=%llu",
                exc->kind, uam_exc_kind_str(exc->kind), (unsigned long long)exc->pc,
                (unsigned long long)exc->cause, (unsigned long long)exc->tval,
                (unsigned long long)x->cpu->icount);
        trace_cpu_end(x->trace_out, x->cpu);
        funlockfile(x->trace_out);
    }
    if (x->exc_hooks.live) {
        x->cpu->pc = (exc->flags & UAM_EXC_F_CONT) ? exc->parent_pc : exc->pc;
        if (exc_hooks_call(x, exc) == UAM_HOOK_STOP)
            return false;
    }
    if (x->cpu->frames)   /* the handler's exception return pops it (frames.h) */
        uam_frame_mark(x->cpu->frames, (exc->flags & UAM_EXC_F_CONT) ? exc->parent_pc : exc->pc);
    x->stats.exceptions++;
    if (x->hist)
        hist_add(x, UAM_HIST_EXC, exc->kind, exc->pc, exc->cause, exc->tval);
    uam_cpu_observe_exception(x->cpu, exc);
    x->cpu->isa->take_exception(x->cpu, exc);
    return true;
}

#if !UAM_RUN_CYCLES
int uam_exec_add_exc_hook(uam_exec *x, uam_exc_hook_fn fn, void *ctx)
{
    return fn ? uam_subs_add(&x->exc_hooks, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_exec_remove_exc_hook(uam_exec *x, int id)
{
    uam_subs_remove(&x->exc_hooks, id);
}

int uam_exec_add_irq_hook(uam_exec *x, uam_irq_hook_fn fn, void *ctx)
{
    return fn ? uam_subs_add(&x->irq_hooks, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_exec_remove_irq_hook(uam_exec *x, int id)
{
    uam_subs_remove(&x->irq_hooks, id);
}

int uam_exec_add_cpu_observer(uam_exec *x, const uam_cpu_observer *obs)
{
    return obs ? uam_subs_add(&x->cpu->obs, NULL, obs, NULL) : -1;
}

void uam_exec_remove_cpu_observer(uam_exec *x, int id)
{
    uam_subs_remove(&x->cpu->obs, id);
}
#endif

static bool trace_block(const uam_exec *x, uint64_t pc)
{
    return (x->trace & UAM_TRACE_BLOCKS) && x->cpu->icount >= x->trace_after
        && pc >= x->trace_lo && (x->trace_hi == 0 || pc < x->trace_hi);
}

/* Virtual time at which a run stops with UAM_STOP_TIME_LIMIT. */
static uint64_t time_limit(const uam_run *r)
{
    return r->max_time && r->max_time < UAM_SCHED_TIME_MAX ? r->max_time : UAM_SCHED_TIME_MAX;
}

/* Stall rounds (timers fired or time advanced) in a row with no instruction
 * retired on any hart; the count restarts whenever one has. */
static uint64_t stall_rounds(uam_run *r)
{
    uint64_t progress = 0;
    for (uint32_t i = 0; i < r->n_harts; i++)
        progress += r->harts[i]->cpu->icount;   /* every processor's (saved in snapshots) */
    if (progress != r->stall_icount) {
        r->stall_icount = progress;
        r->stall = 0;
    }
    return r->stall;
}

static bool stalled(const uam_run *r)
{
    return r->max_stall && r->stall >= r->max_stall;
}

/* Timers fired with every hart waiting and none retired since the last idle (stall_rounds
 * noted the instructions there): a stall round. The idle skipped time to them, and if they
 * cannot wake a hart it is back with nothing retired. Counted where they fire, not where the
 * idle reached them, so that the count is the same wherever the runs are cut and whenever a
 * timer due at a run's limit was armed: before the idle (it stops on it) or after it
 * stopped there short of the next (a message taken in between runs, due at the tick the
 * turn ended on: T4b). Waiting on host input alone (no timer firing) is not a round. Only
 * saved state decides it (waiting, the instructions, stall_icount): a run restored from a
 * snapshot counts as the one it was taken from. Nor is a firing of grant timers alone (`fired`
 * timers, link.c): where they stand the host's timing decides. */
static void stall_fired(uam_run *x, unsigned fired)
{
    const uint32_t grants = x->sched->grants;
    x->sched->grants = 0;
    if (grants >= fired)
        return;
    uint64_t progress = 0;
    for (uint32_t i = 0; i < x->n_harts; i++) {
        if (!x->harts[i]->cpu->waiting)
            return;
        progress += x->harts[i]->cpu->icount;
    }
    if (progress == x->stall_icount)
        x->stall++;
}

/* Whether a recorder's or replayer's input is armed (record.h; a link node's message that goes
 * by its arrival too, link_route.h): only looked at once max_stall rounds passed. */
static bool input_armed(const uam_sched *s)
{
    for (const uam_timer *t = s->head; t; t = t->next)
        if (t->order == UAM_TIMER_ORDER_INPUT || t->order == UAM_TIMER_ORDER_FEED
            || uam_link_arrival_timer(t))
            return true;
    return false;
}

/* The passive timers due before `to` (an idle's skip), each at its tick. */
static __attribute__((noinline, cold)) void idle_passive(uam_sched *s, uint64_t to)
{
    while (s->passive && s->passive->when < to) {
        uam_sched_skip_to(s, s->passive->when);
        uam_sched_run_passive(s, s->passive->when + 1);
    }
}

/* Every hart is idle: advance virtual time (never past tlimit, which is above
 * now), or block on host input. Returns UAM_STOP_NONE to keep running. `count`: the
 * stall round is counted here on reaching the timer (several harts on cycle clocks, whose
 * rounds fire timers met inside a round uncounted), else where it fires (stall_fired).
 * A stop requested since the run loop last looked (a timer that fired just before, a
 * host event, a signal) is seen here, where it was asked: time does not move. One
 * requested while the host waited (host.idle) is seen where the wait began. */
static uam_stop_reason idle(uam_run *x, uint64_t tlimit, bool count)
{
    if (uam_run_stop_asked(x))
        return UAM_STOP_REQUEST;
    uint64_t next = uam_sched_next(x->sched), now = uam_sched_now(x->sched);
    uint64_t ticks = next == UINT64_MAX ? UINT64_MAX : (next > now ? next - now : 0);
    /* A replayed node whose hub kept time: the recording's harts waited for its grants, which
     * went on with nothing armed and whatever the stall rounds. So does a run to a given tick
     * (sleep_to). */
    const uint64_t to = x->hub_until > x->sleep_to ? x->hub_until : x->sleep_to;
    const bool granted = now < to;
    if (granted && ticks == UINT64_MAX)
        ticks = to - now;
    uint64_t skip = ticks;
    stall_rounds(x);
    x->sched->grants = 0;   /* (of those that fired while a hart ran) */
    if (stalled(x) && (granted || input_armed(x->sched)))
        x->stall = 0;   /* the host input the wait below waits for is armed already: a
                         * recorder's or replayer's entry (record.h) */
    if (stalled(x)) {
        /* max_stall timer events have not woken the hart: only host input
         * can. Wait for it as if no timer were armed (no CPU spent; a signal
         * interrupts the wait), then give the timers another max_stall rounds,
         * since the input may need them to reach the hart. With nothing that
         * could deliver input this is a livelock, decided in virtual time. */
        if (!x->host.idle || !x->host.idle(x->host.ctx, UINT64_MAX, &skip))
            return uam_run_stop_asked(x) ? UAM_STOP_REQUEST : UAM_STOP_LIVELOCK;
        if (uam_run_stop_asked(x))
            return UAM_STOP_REQUEST;
        x->stall = 0;
        if (skip > ticks)
            skip = ticks;
    } else if (x->host.idle) {
        if (!x->host.idle(x->host.ctx, ticks, &skip))
            return uam_run_stop_asked(x) ? UAM_STOP_REQUEST : UAM_STOP_DEADLOCK;
        if (uam_run_stop_asked(x))
            return UAM_STOP_REQUEST;
        if (skip > ticks)
            skip = ticks;
    } else if (ticks == UINT64_MAX) {
        return UAM_STOP_DEADLOCK;
    }
    /* A timer the host's poll armed before the one skipped to (a recorder's entry at the
     * next tick, record.h): the skip stops there, for it to fire at its tick. */
    const uint64_t armed = uam_sched_next(x->sched);
    if (armed < next)
        skip = armed <= now ? 0 : armed - now < skip ? armed - now : skip;
    if (skip == UINT64_MAX)
        skip = 0;
    if (skip > tlimit - now)
        skip = tlimit - now;
    /* Passive timers (clock.h) of ticks before the skip's end fire at their ticks, nothing
     * of the guest moving; one at its end once its tick is complete, as anywhere. */
    if (__builtin_expect(x->sched->passive != NULL, 0))
        idle_passive(x->sched, now + skip);
    if (skip) {
        uam_sched_skip_to(x->sched, now + skip);
        x->idle_ticks += skip;
    }
    /* Reaching the next timer is a stall round: it fires, and if that cannot wake the hart
     * we are back here with nothing retired. Counted when it fires (stall_fired), or here
     * with `count`. Waiting on host input alone (no timer) is not, nor is a skip that ends
     * at the run's time limit, short of the timer or on its tick: the next run reaches it
     * and counts it, so a run cut anywhere counts as one whole run does. */
    if (count && next != UINT64_MAX && skip == ticks && now + skip < tlimit)
        x->stall++;
    return UAM_STOP_NONE;
}

#if UAM_RUN_CYCLES
/* An entry at a boundary of a hart on a cost table that can add `add` cycles (bt.exc, a
 * fetch fault's; bt.reset, a requested reset's; REDESIGN 23.18) and the time limit T
 * (UAM_SCHED_TIME_MAX or more: none): ending past the last cycle whose tick is at or before
 * T, it is held, x->hold the root tick it would end at, as an interrupt's
 * (bus_timing.c, entry_held). Nothing changes: the run that goes on comes round to this
 * boundary and makes the entry there. */
static __attribute__((noinline, cold)) bool boundary_held(uam_exec *x, uint64_t add, uint64_t T)
{
    if (!add || T >= UAM_SCHED_TIME_MAX)
        return false;
    uam_cycle_node *cc = uam_cycle_of(x->cpu->clock);
    const uint64_t at = x->cpu->cycles;
    const uint64_t e = add > UINT64_MAX - at ? UINT64_MAX : at + add;
    if (e <= uam_cycle_first(cc, T + 1) - 1)
        return false;
    const uint64_t h = uam_cycle_tick(cc, e);
    x->hold = h ? h : 1;
    return true;
}
#endif

/* No translation of the block at x's pc is cached: translate it. NULL: none could be
 * made, and *why is the stop, or UAM_STOP_NONE when the fetch fault was delivered. In the
 * cycle form `T` is the run's time limit: a fetch fault whose entry would not fit before it
 * (bt.exc) is held there, *why UAM_STOP_TIME_LIMIT, nothing delivered. */
#if UAM_RUN_CYCLES
static __attribute__((noinline)) uam_block *translate_missing(uam_exec *x, uam_stop_reason *why,
                                                              uint64_t T)
#else
static __attribute__((noinline)) uam_block *translate_missing(uam_exec *x, uam_stop_reason *why)
#endif
{
    uam_cpu *cpu = x->cpu;
    uam_status st;
    uam_exception exc;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uam_block *blk = translate(x, cpu->pc, &st, &exc);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    x->stats.translate_ns += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000LL
                                        + (t1.tv_nsec - t0.tv_nsec));
    if (blk)
        return blk;
    if (st == UAM_ERR_FAULT) {
#if UAM_RUN_CYCLES
        if (__builtin_expect(x->bt.exc != 0, 0) && boundary_held(x, x->bt.exc, T)) {
            *why = UAM_STOP_TIME_LIMIT;
            return NULL;
        }
#endif
        /* The same fetch fault again without a single instruction in between: the
         * handler itself is unfetchable and the hart can never make progress. */
        if (x->last_fetch_fault_valid && x->last_fetch_fault_pc == cpu->pc
            && x->last_fetch_fault_icount == cpu->icount) {
            *why = UAM_STOP_FAULT_LOOP;
            return NULL;
        }
        x->last_fetch_fault_valid = true;
        x->last_fetch_fault_pc = cpu->pc;
        x->last_fetch_fault_icount = cpu->icount;
        if (!deliver(x, &exc))
            *why = UAM_STOP_EXC_HOOK;
        return NULL;
    }
    uam_log(UAM_LOG_ERROR, "exec", "translation failed at 0x%llx: %s",
            (unsigned long long)cpu->pc, uam_status_str(st));
    *why = UAM_STOP_ERROR;
    return NULL;
}

/* An interrupt was taken on x's processor from `from_pc`: count, record, trace and
 * tell the interrupt hooks (false: one asked to stop). */
static __attribute__((noinline)) bool irq_taken(uam_exec *x, uint64_t from_pc)
{
    uam_cpu *cpu = x->cpu;
    const uam_isa *isa = cpu->isa;
    x->stats.interrupts++;
    cpu->waiting = false;
    /* Block coverage: the handler gets a history of its own (cpu.h). */
    if (cpu->cov && cpu->cov->contexts && uam_cov_pass_covers(x->cov_pass, from_pc))
        uam_cov_irq_enter(cpu->cov, from_pc);
    if (cpu->frames)
        uam_frame_mark(cpu->frames, from_pc);
    if (x->hist || cpu->obs.live) {
        const uint64_t lines = isa->irq_lines ? isa->irq_lines(cpu) : 0;
        if (x->hist)
            hist_add(x, UAM_HIST_IRQ, UAM_EXC_TRAP, cpu->pc, from_pc, lines);
        uam_cpu_observe_interrupt(cpu, from_pc, cpu->pc, lines);
    }
    if (trace_event(x)) {
        flockfile(x->trace_out);   /* the line whole beside another thread's */
        fprintf(x->trace_out, "irq: entered handler at 0x%llx from pc=0x%llx",
                (unsigned long long)cpu->pc, (unsigned long long)from_pc);
        if (isa->irq_lines)
            fprintf(x->trace_out, " lines=0x%llx", (unsigned long long)isa->irq_lines(cpu));
        fprintf(x->trace_out, " icount=%llu", (unsigned long long)cpu->icount);
        trace_cpu_end(x->trace_out, cpu);
        funlockfile(x->trace_out);
    }
    if (x->irq_hooks.live) {
        const uam_interrupt irq = { .from_pc = from_pc, .handler_pc = cpu->pc,
                                    .lines = isa->irq_lines ? isa->irq_lines(cpu) : 0 };
        if (irq_hooks_call(x, cpu, &irq) == UAM_HOOK_STOP)
            return false;
    }
    return true;
}

/* A requested reset, between blocks of x's processor: through the reset handler (false:
 * there is none), then every hart's translations of the old state are let go. */
static __attribute__((noinline, cold)) bool do_reset(uam_run *c, uam_exec *x)
{
    c->reset_request = false;
    if (!c->reset_fn)
        return false;
    c->resets++;
    if (trace_event(x)) {
        flockfile(x->trace_out);   /* the line whole beside another thread's */
        fprintf(x->trace_out, "reset: %s icount=%llu",
                c->reset_kind == UAM_RESET_SYSTEM ? "system"
                : c->reset_kind == UAM_RESET_CPU ? "cpu" : "domain",
                (unsigned long long)x->cpu->icount);
        trace_cpu_end(x->trace_out, x->cpu);
        funlockfile(x->trace_out);
    }
    c->reset_fn(c->reset_ctx, c->reset_kind);
    for (uint32_t i = 0; i < c->n_harts; i++) {
        uam_exec *e = c->harts[i];
        if (e->jit)
            uam_cpu_dtlb_flush(e->cpu);
        e->last_fetch_fault_valid = false;
        e->hook_fired = false;
    }
    return true;
}

/* Internal results of run_loop in a multiprocessor slice. */
#define STOP_SLICE ((uam_stop_reason)0x100)   /* the slice's instructions ran */
#define STOP_IDLE  ((uam_stop_reason)0x101)   /* the processor waits */
#define STOP_RESYNC ((uam_stop_reason)0x102)  /* a snapshot was restored: slice state is new */

#if UAM_RUN_CYCLES
/* A fixed spin pass (uam_spin_fixed true, its values in t) of a hart on a cycle clock: how
 * many passes start before its deadline, at most `room`. */
static uint64_t spin_passes(const uam_cpu *cpu, const uam_block *blk, const uint64_t *t,
                            uint64_t room)
{
    const uint64_t cost = uam_spin_pass_cost(blk, t);
    const uint64_t k = (cpu->icount_deadline - cpu->cycles) / cost;
    return k < room ? k : room;
}
#endif

#if UAM_RUN_CYCLES
/* The instruction bound of a hart on a cycle clock, by whole blocks, where it stops the hart
 * before the timers do and instructions may cost more than one cycle (run_loop.inc, 7): at
 * most `left` (>= 1) more instructions may start, and `timed` is the deadline of the timers
 * and the time limit in its cycles. Read as a time bound (6) it stops blocks part-way
 * wherever a cycle count falls, at pcs no block starts at, each a new translation (and
 * again whenever the code's page is written); this one stops them at their ends, but for
 * the last block. Sets icount_deadline and returns how many blocks may be entered by
 * chaining:
 *   - blk fits in `left`: no deadline but the timers', and as many hops as fit whole at the
 *     size of the largest block translated (max_guest: only translated blocks are chained
 *     into); when they run out native code is given the next such budget where it is
 *     (jit.c, jit_br_refill), not the run loop, which would give the same;
 *   - the limit falls inside blk: no hop, and the deadline where its instruction number
 *     `left` starts if no dynamic cost or stall comes before it: that one and those after it
 *     start at or past the deadline (one before it may too, after a dynamic cost or a stall:
 *     sooner, which is safe, and the loop comes round with the rest).
 * Either way at most `left` instructions start, the bound of 19.6, and a run stops at its
 * bound where the time bound stopped it: at the first instruction past it that may stop. */
static __attribute__((noinline)) uint32_t bound_by_blocks(uam_exec *x, const uam_block *blk,
                                                         uint64_t left, uint64_t timed)
{
    uam_cpu *cpu = x->cpu;
    if (blk->n_guest <= left) {
        cpu->icount_deadline = timed;
        const uint64_t k = (left - blk->n_guest) / (x->max_guest ? x->max_guest : 1);
        return k < UINT32_MAX ? (uint32_t)k : UINT32_MAX;
    }
    uint64_t at = cpu->cycles, n = 0;
    for (uint32_t i = 0; i < blk->n_insn && n < left; i++)
        if (blk->insn[i].op == UAM_OP_IMARK) {
            at += uam_imark_cost(&blk->insn[i]);
            n++;
        }
    cpu->icount_deadline = at < timed ? at : timed;
    return 0;
}

/*
 * The time limit of a hart on a cost table (REDESIGN 22.17): no instruction ends past it.
 * Every other deadline (a timer, a round's end, the instruction bound) stops a hart before
 * an instruction that starts at or past it; the time limit stops it before one that would
 * end past it, so that a machine never stands past the limit of its run (a world's grant),
 * whatever its instructions cost. An instruction's end is taken at its worst: its static
 * cost and every dynamic cost of it taken (a branch taken, a repeat, a skip), so a hart may
 * stop before an instruction that would have fit, never after one that does not.
 */

/* An instruction group of blk at insn index i (an IMARK and its continuations, which run
 * whole): its static cost and its worst, every dynamic cost (UAM_OP_COST) of an immediate
 * taken and, for each of its accesses, what a stall, or a steal an access arms, adds to it
 * as the machine's devices declared (uam_device_max_stall; none proven to reach RAM or
 * ROM): an LD's, an ST's, an AMO's or a CAS's by its width and kind (bt.acc: `allow` and
 * the further calls into devices of an access the bus serves in pieces), a helper's as it
 * declares them (ir.h, uam_helper_desc.accesses) and a system register op's as its ISA
 * does (isa.h, sysreg_accesses), each an access of up to the ISA's widest (bt.any).
 * *raises: whether it may raise an exception (an op that may fault, a helper that may: what
 * the IR verifier counts as faulting), whose entry the caller adds (bt.exc). A computed
 * cost (a temp: no lifter of an ISA's cost table emits one) is not foreseen, nor is a stall
 * or steal no device declared. The index past the group. */
static uint32_t group_cost(const uam_block *blk, uint32_t i, const uam_bus_hart *bt,
                           const uam_cpu *cpu, uint64_t *st, uint64_t *worst, bool *raises)
{
    uint64_t s = 0, w = 0;
    bool seen = false, r = false;
    const uam_helper_table *ht = &cpu->isa->helpers;
    for (; i < blk->n_insn; i++) {
        const uam_insn *in = &blk->insn[i];
        if (in->op == UAM_OP_IMARK) {
            if (seen && !(in->flags & UAM_IMARK_CONT))
                break;
            seen = true;
            s += uam_imark_cost(in);
        } else if (in->op == UAM_OP_COST) {
            const uint64_t c = uam_ref_is_imm(in->a)
                             ? blk->imm[uam_ref_index(in->a)] & uam_mask(in->width) : 0;
            w = c > UINT64_MAX - w ? UINT64_MAX : w + c;
        } else if (bt->allow) {
            uint64_t a = 0, n = 0;
            if (in->op == UAM_OP_LD || in->op == UAM_OP_ST || in->op == UAM_OP_AMO
                || in->op == UAM_OP_CAS) {
                const unsigned b = in->width / 8;
                const unsigned wi = b >= 8 ? 3 : b >= 4 ? 2 : b >= 2 ? 1 : 0;
                a = bt->acc[in->op == UAM_OP_LD ? UAM_BUS_CALLS_READ
                            : in->op == UAM_OP_ST ? UAM_BUS_CALLS_WRITE : UAM_BUS_CALLS_RMW][wi];
            } else if (in->op == UAM_OP_HELPER && in->aux < ht->count) {
                n = ht->desc[in->aux].accesses;
            } else if ((in->op == UAM_OP_SYSRD || in->op == UAM_OP_SYSWR) && cpu->isa->sysreg_accesses) {
                n = cpu->isa->sysreg_accesses(cpu, in->aux, in->op == UAM_OP_SYSWR);
            }
            if (n)
                a = bt->any > UINT64_MAX / n ? UINT64_MAX : n * bt->any;
            w = a > UINT64_MAX - w ? UINT64_MAX : w + a;
            if (uam_opinfo_table[in->op].props & UAM_P_FAULT
                || (in->op == UAM_OP_HELPER && in->aux < ht->count
                    && ht->desc[in->aux].effect & UAM_HELPER_MAY_FAULT))
                r = true;
        }
    }
    *st = s;
    *worst = w > UINT64_MAX - s ? UINT64_MAX : s + w;
    *raises = r;
    return i;
}

/* The worst of blk's instruction groups and, on top, the larger of an interrupt's entry
 * (bt.entry) and an exception's (bt.exc), so that a hart far from its limit by this is also
 * far enough for either entry after any of its instructions (limit_rule); all 0 without
 * declared stalls. (On every ISA an interrupt's entry is at least its exception's, so the
 * larger is bt.entry; the larger keeps the bound for an ISA whose exception's is more, and
 * a group that cannot raise one needs nothing of it.) x->max_cost is the most over the
 * blocks the hart translated. */
static uint64_t block_worst(const uam_block *blk, const uam_bus_hart *bt, const uam_cpu *cpu)
{
    uint64_t most = 1;
    for (uint32_t i = 0; i < blk->n_insn;) {
        uint64_t st, w;
        bool raises;
        const uint32_t next = group_cost(blk, i, bt, cpu, &st, &w, &raises);
        if (w > most)
            most = w;
        i = next > i ? next : i + 1;
    }
    const uint64_t e = bt->entry > bt->exc ? bt->entry : bt->exc;
    return most > UINT64_MAX - e ? UINT64_MAX : most + e;
}

#define LIMIT_HELD UINT64_MAX   /* limit_rule: the next instruction does not fit */

/* The deadline the time limit T (< UAM_SCHED_TIME_MAX) puts on blk, about to run on x's
 * hart (a cost table), in its cycles; its last cycle at T is `end` (the last whose tick is
 * at or before T). Far from it (more than the worst instruction the hart has away), a
 * deadline at which any instruction that starts before it ends by `end`: blocks chain as
 * they do. Within that (*tail set), blk alone, as many of its groups as fit by their
 * worst: the deadline where the first that does not would start had no dynamic cost run
 * before it (one before it may stop sooner, which is safe: the loop comes round with the
 * rest), and no chained jump. LIMIT_HELD if blk's first group does not fit: x->hold is
 * then the root tick it would end at, and the run stops at the time limit short of T. On
 * a bus-timed hart the steals armed and not yet taken (bt.steal_total) may land in any of
 * the instructions: they are foreseen once, before the first (a hart without bus timing
 * takes them at a boundary, which holds them itself: bus_timing.c).
 * An interrupt's entry (bt.entry, where the machine declares stalls; REDESIGN 23.18) is
 * held at a boundary where it would not fit (bus_timing.c, uam_bus_irq_boundary), and
 * whether it is held must not depend on where blocks happen to end: so blk stops at the
 * first boundary after its first group from which an entry might not fit (its worst
 * arrival plus bt.entry past `end`), and the loop comes round there. Every boundary at which
 * an entry would not fit is then a boundary of the loop, however the run is cut (the worst
 * arrival is never before the true one; max_cost holds bt.entry too, block_worst).
 * An exception's entry (bt.exc) is foreseen on every group that may raise one: such a
 * group runs only where it fits with the entry, by its worst (an exception ends the block,
 * so the groups after it arrive by the group's worst alone). */
static uint64_t limit_rule(uam_exec *x, uam_cycle_node *cc, const uam_block *blk, uint64_t T,
                           bool *tail)
{
    const uint64_t at = x->cpu->cycles;
    const uint64_t end = uam_cycle_first(cc, T + 1) - 1;   /* count(T): T > now >= t0 */
    const uint64_t steal = x->b.bus ? x->bt.steal_total : 0;
    uint64_t most = x->max_cost ? x->max_cost : 1;
    most = steal > UINT64_MAX - most ? UINT64_MAX : most + steal;
    if (end >= at && end - at >= most)
        return end - (most - 1);
    const uint64_t from = steal > UINT64_MAX - at ? UINT64_MAX : at + steal;
    uint64_t worst_at = from, st_at = at;
    const uint64_t entry = x->bt.entry;
    unsigned k = 0;
    for (uint32_t i = 0; i < blk->n_insn;) {
        uint64_t st, w;
        bool raises;
        const uint32_t next = group_cost(blk, i, &x->bt, x->cpu, &st, &w, &raises);
        if (next == i)
            break;
        const uint64_t we = raises && x->bt.exc ? (x->bt.exc > UINT64_MAX - w ? UINT64_MAX : w + x->bt.exc)
                                                : w;
        if (worst_at > end || we > end - worst_at || (k && entry && end - worst_at < entry)) {
            if (!k) {
                const uint64_t e = we > UINT64_MAX - from ? UINT64_MAX : from + we;
                const uint64_t h = uam_cycle_tick(cc, e);
                x->hold = h ? h : 1;
                return LIMIT_HELD;
            }
            break;
        }
        worst_at += w;
        st_at += st;
        k++;
        i = next;
    }
    *tail = true;
    return st_at;
}
#endif

/* Run x's processor until `limit` (its icount) or a stop. In a slice (smp),
 * reaching the limit is STOP_SLICE and waiting is STOP_IDLE: the caller
 * decides. Requests, the host bridge and resets are the run state's. In the cycle unit
 * (run_cycles.c) the same loop with `cyc` true: the cycle form, for a hart on a cycle
 * clock (run_loop.inc). Each form in a unit of its own: this one is compiled exactly as
 * before, the compiler deciding what to inline into it with one caller of each helper in
 * view. */
RUN_HOT
static uam_stop_reason run_loop(uam_exec *x, uint64_t limit, uint64_t tlimit, bool smp)
{
    const bool cyc = UAM_RUN_CYCLES;
#include "run_loop.inc"
}

/* ---- multiprocessor scheduling ------------------------------------------ */

#if !UAM_RUN_CYCLES
bool uam_exec_instrumented(const uam_exec *x)
{
    return x->n_hooks || x->n_passes || x->exc_hooks.live || x->irq_hooks.live
        || x->cpu->obs.live || x->hist || x->cov_pass || x->cmp_pass || x->frame_pass
        || x->call_subs.live;
}
#endif

#if UAM_RUN_CYCLES
/*
 * Several harts, each on a cycle clock (REDESIGN 19.9): rounds of time. Round n covers the
 * timeline up to its end, the first multiple of --quantum root ticks past where the
 * timeline stood when it began (slice_left holds it: 0, a round not begun). Each hart, in
 * hart order, runs from its own time to its turn's end, the barrier: the round's end or the
 * next timer, whichever comes first, read again as timers are armed and cancelled. No hart
 * passes a timer; once every hart has reached it (the floor, the least of their times, is
 * at or past it) it fires, between turns, and the round goes on from the first hart. A
 * hart that waits with no wake has its time set to its barrier (catch-up, counted idle)
 * and gives up its turn. A round in which no hart retired an instruction and none woke
 * skips time as the instruction clock's does (idle). The timeline the devices read is
 * monotone, the latest time a hart has shown it (sched.h, uam_cycle_node).
 * The time limit is no barrier: it pauses the run inside the running hart's turn, as the
 * instruction limit does. The hart pauses where it would start an instruction at or past
 * the limit, or (a cost table) before one that would end past it (limit_rule), or where
 * its catch-up as it waits would pass the limit. The limit is tested before the barrier: a
 * limit that falls on one (a round's end, a timer's tick) pauses the turn there too, so the
 * state at a pause is the same whether or not a timer due at the limit was armed before the
 * run. The next run goes on in that turn: the same hart from where it stands, then the later
 * harts, as the run that was not cut has them. An idle that stops the run (the time limit,
 * short of its timer or on its tick, counting no stall round there; nothing armed; a stop
 * asked) leaves the round over with nothing run in it, and the next run goes on with that
 * idle. Every turn's end is a function of the harts' times and the timers, so the
 * interleaving is the same on either backend and however a run is cut by an instruction
 * limit, a time limit, a snapshot or a hook.
 */

/* The barrier of a turn that ends at `end` at the latest (the round's end): the next
 * timer if it comes first. */
static uint64_t barrier(const uam_run *x, uint64_t end)
{
    const uint64_t next = uam_sched_next(x->sched);
    return next < end ? next : end;
}

/* The tick of the timeline a hart on a cycle clock stands at. */
static uint64_t hart_tick(const uam_cpu *cpu)
{
    return uam_clock_tick_of(cpu->clock, cpu->cycles);
}

/* The floor: the timeline tick every hart has reached. */
static uint64_t floor_of(const uam_run *x)
{
    uint64_t f = UINT64_MAX;
    for (uint32_t i = 0; i < x->n_harts; i++) {
        const uint64_t t = hart_tick(x->harts[i]->cpu);
        f = t < f ? t : f;
    }
    return f;
}

static uam_stop_reason run_smp(uam_run *x, uint64_t max_insns)
{
    const uint64_t tlimit = time_limit(x);
    const uint64_t start = x->retired;
    const uint64_t q = x->quantum ? x->quantum : 4096;
    uam_sched *s = x->sched;
    uam_stop_reason why = UAM_STOP_NONE;
    x->switched_in = NULL;   /* whatever happened between runs, the first turn switches */
    run_on(x, NULL);

    while (why == UAM_STOP_NONE) {
        /* The rest of the round, from where the last run left it (a turn paused at a limit
         * goes on). */
        while (x->slice_cpu < x->n_harts && why == UAM_STOP_NONE) {
            if (!x->slice_left) {   /* a round begins (now: no hart runs) */
                const uint64_t now = uam_sched_now(s);
                x->slice_left = now < UAM_SCHED_TIME_MAX ? (now / q + 1) * q : UAM_SCHED_TIME_MAX;
            }
            const uint64_t end = x->slice_left;
            const uint32_t i = x->slice_cpu;
            uam_exec *e = x->harts[i];
            uam_cpu *cpu = e->cpu;
            uam_cycle_node *cc = uam_cycle_of(cpu->clock);
            /* (a hart may pass the limit by an instruction group: a delay slot) */
            const uint64_t done = x->retired - start;
            const uint64_t left = !max_insns ? UINT64_MAX : done < max_insns ? max_insns - done : 0;
            if (left == 0) {
                why = UAM_STOP_INSN_LIMIT;
                break;
            }
            run_on(x, cpu);
            if (cpu != x->switched_in) {
                x->switched_in = cpu;
                if (cpu->isa->switch_in) {
                    uam_cpu_fp_fold(cpu);
                    cpu->isa->switch_in(cpu);
                }
            }
            const uint64_t before = cpu->icount;
            x->slice_base = before;
            uam_stop_reason r = run_loop(e, left == UINT64_MAX ? UINT64_MAX : before + left, end,
                                         true);
            if (r == STOP_RESYNC) {
                /* A hook restored a snapshot: every processor, the round and the timeline
                 * are the snapshot's now. Carry on from there. */
                x->smp_resync = false;
                x->switched_in = NULL;
                continue;
            }
            uam_cycle_moved(cc);   /* the timeline the next turn starts from */
            const uint64_t ran = cpu->icount - before;
            x->retired += ran;
            x->round_ran |= ran != 0;
            if (r == STOP_IDLE) {
                /* It waits with no wake: to its barrier at once, its turn given up; or, the
                 * time limit at or before the barrier, to its first cycle at the limit, where
                 * the run pauses inside the turn, the hart still waiting (the next run goes
                 * on with the catch-up). */
                const uint64_t b = barrier(x, end);
                const uint64_t to = uam_cycle_first(cc, tlimit < b ? tlimit : b);
                if (to > cpu->cycles) {
                    cc->idle += to - cpu->cycles;
                    cpu->cycles = to;
                    uam_cycle_moved(cc);
                }
                if (tlimit <= b) {
                    why = UAM_STOP_TIME_LIMIT;
                    break;
                }
            }
            if (r == STOP_IDLE || (r != UAM_STOP_TIME_LIMIT
                                   && cpu->cycles >= uam_cycle_first(cc, barrier(x, end)))) {
                /* Its turn is over (a turn paused at the time limit is not, a barrier on the
                 * limit or not) and other harts run next: they may write what it holds a
                 * reservation on, so it is lost (as on the instruction clock, only here, so
                 * that split runs interleave identically). */
                cpu->resv.valid = false;
                x->slice_cpu++;
            }
            if (r != STOP_SLICE && r != STOP_IDLE) {
                why = r;
                x->ended_by = cpu;
            }
        }
        if (why != UAM_STOP_NONE)
            break;
        run_on(x, NULL);
        bool ran = false;
        if (!x->slice_left) {
            /* The last run ended in the idle (below: the round over and nothing run in it,
             * slice_left 0, slice_cpu past the last hart): this one goes on with it, as the
             * run that was not cut does. A timer armed in between and due where it stopped
             * (a world's message due at the tick the run was cut at, or one that wakes a
             * machine that waited with nothing armed) is reached by the idle, which counts
             * its stall round, rather than met by rounds, which count none (REDESIGN 22.17). */
            if (uam_sched_now(s) >= tlimit) {
                why = UAM_STOP_TIME_LIMIT;
                break;
            }
            x->slice_cpu = 0;
        } else {
            /* Every hart has had its turn: what is due where all of them stand fires. */
            x->slice_cpu = 0;
            const uint64_t floor = floor_of(x);
            if (floor >= tlimit) {   /* every hart has reached the time limit (as in run_loop,
                                      * before what is due there fires) */
                why = UAM_STOP_TIME_LIMIT;
                break;
            }
            /* Passive timers (clock.h) of the ticks every hart has completed, before the
             * guest's timers due at the floor. */
            uam_sched_run_passive_before(s, floor);
            if (floor > x->fire_floor)
                x->fire_floor = floor;
            const unsigned fired = uam_sched_run_due_to(s, floor);
            if (fired == UAM_SCHED_MAX_FIRE && uam_sched_next(s) <= floor) {
                x->stall = stall_rounds(x) + 1;   /* a timer storm, as in run_loop */
                if (stalled(x))
                    why = UAM_STOP_LIVELOCK;
                continue;
            }
            if (floor < x->slice_left)
                continue;   /* the round goes on past the timer */
            /* The round is over. */
            ran = x->round_ran;
            x->slice_left = 0;
            x->round_ran = false;
        }
        if (!ran) {
            /* every hart waited the round through: skip time (or wait for the host) */
            bool woke = false;
            for (uint32_t i = 0; i < x->n_harts && !woke; i++)
                woke = x->harts[i]->cpu->isa->irq_wakeup(x->harts[i]->cpu) ||
                       !x->harts[i]->cpu->waiting;
            if (!woke) {
                why = idle(x, tlimit, true);
                if (why == UAM_STOP_NONE && uam_sched_now(s) > x->fire_floor)
                    x->fire_floor = uam_sched_now(s);   /* its skip fired the passive ones */
                /* Harts gone on to a given tick with nothing armed (sleep_to: a replay, at
                 * its log's end) stand there as at a limit, and idle again: no round begins. */
                const bool slept = x->sleep_to && uam_sched_now(s) == x->sleep_to
                                   && uam_sched_next(s) == UINT64_MAX;
                if (why == UAM_STOP_NONE && (uam_sched_now(s) >= tlimit || slept)) {
                    /* The idle reached the time limit, short of the timer or on its tick
                     * (the timer fires in the next run, which goes on with the idle). Each
                     * hart waits on to the limit, as a turn's wait does. */
                    const uint64_t at = uam_sched_now(s);
                    for (uint32_t i = 0; i < x->n_harts; i++) {
                        uam_cpu *cpu = x->harts[i]->cpu;
                        uam_cycle_node *cc = uam_cycle_of(cpu->clock);
                        const uint64_t to = uam_cycle_first(cc, at < tlimit ? at : tlimit);
                        if (to > cpu->cycles) {
                            cc->idle += to - cpu->cycles;
                            cpu->cycles = to;
                            uam_cycle_moved(cc);
                        }
                    }
                    if (at >= tlimit)
                        why = UAM_STOP_TIME_LIMIT;
                }
                /* The idle stopped the run (the time limit above, nothing armed, a stop
                 * asked): it ends with the round over and nothing run in it, and the next
                 * run goes on with the idle (above). */
                if (why != UAM_STOP_NONE || slept)
                    x->slice_cpu = x->n_harts;
            }
        }
    }
    run_on(x, NULL);
    return why;
}
#else
static uam_stop_reason run_smp(uam_run *x, uint64_t max_insns)
{
    const uint64_t tlimit = time_limit(x);
    const uint64_t start = x->retired;
    const uint32_t q = x->quantum ? x->quantum : 4096;
    uam_sched *s = x->sched;
    uam_stop_reason why = UAM_STOP_NONE;
    x->switched_in = NULL;   /* whatever happened between runs, the first slice switches */

    while (why == UAM_STOP_NONE) {
        /* The rest of the round, from where the last run left it. */
        while (x->slice_cpu < x->n_harts && why == UAM_STOP_NONE) {
            const uint32_t i = x->slice_cpu;
            uam_exec *e = x->harts[i];
            uam_cpu *cpu = e->cpu;
            /* (a hart may pass the limit by an instruction group: a delay slot) */
            const uint64_t done = x->retired - start;
            const uint64_t left = !max_insns ? UINT64_MAX : done < max_insns ? max_insns - done : 0;
            if (left == 0) {
                why = UAM_STOP_INSN_LIMIT;
                break;
            }
            if (!x->slice_left)
                x->slice_left = q;
            run_on(x, cpu);
            if (cpu != x->switched_in) {
                /* The running processor changes: what the platform keeps once for
                 * every processor is switched to this one's. */
                x->switched_in = cpu;
                if (cpu->isa->switch_in) {
                    uam_cpu_fp_fold(cpu);
                    cpu->isa->switch_in(cpu);
                }
            }
            uint64_t before = cpu->icount;
            x->slice_base = before;
            uam_stop_reason r = run_loop(e, before + (left < x->slice_left ? left : x->slice_left),
                                         tlimit, true);
            if (r == STOP_RESYNC) {
                /* A hook restored a snapshot: every processor and slice_* are the
                 * snapshot's now. Carry on from there. */
                x->smp_resync = false;
                x->switched_in = NULL;   /* the platform's state is the snapshot's */
                continue;
            }
            uint64_t ran = cpu->icount - before;
            x->retired += ran;
            x->round_ran |= ran != 0;
            x->slice_left = ran < x->slice_left ? x->slice_left - ran : 0;
            if (r == STOP_IDLE || !x->slice_left) {
                /* The slice is over and other processors run next: they may write
                 * what this one holds a reservation on, so it is lost (a
                 * store-conditional may always fail; the next attempt runs within
                 * one slice). Only here, so split runs interleave identically. */
                cpu->resv.valid = false;
                x->slice_cpu++;
                x->slice_left = 0;
            }
            if (r != STOP_SLICE && r != STOP_IDLE) {
                why = r;
                x->ended_by = cpu;
            }
        }
        if (why != UAM_STOP_NONE)
            break;
        /* The round is over. */
        bool ran = x->round_ran;
        x->slice_cpu = 0;
        x->round_ran = false;
        if (!ran) {
            /* every processor waits: skip time (or wait for the host) */
            run_on(x, NULL);
            const unsigned fired = uam_sched_run_due(s);
            if (fired)
                stall_fired(x, fired);
            bool woke = false;
            for (uint32_t i = 0; i < x->n_harts && !woke; i++)
                woke = x->harts[i]->cpu->isa->irq_wakeup(x->harts[i]->cpu) ||
                       !x->harts[i]->cpu->waiting;
            if (!woke)
                why = idle(x, tlimit, false);
            if (why == UAM_STOP_NONE && uam_sched_now(s) >= tlimit)
                why = UAM_STOP_TIME_LIMIT;
        }
    }
    run_on(x, NULL);
    return why;
}
#endif

/* uam_origin provider while the harts run: the processor running; while every hart
 * waits (a timer's device acting between rounds), the first, which a tool takes when it
 * cannot name one. Its names are the hart brick's and its machine's, read where they are. */
static bool exec_origin(void *ctx, uam_origin *out)
{
    const uam_run *x = ctx;
    const uam_cpu *cpu = x->running ? x->running : x->harts[0]->cpu;
    const uam_brick *b = uam_cpu_brick(cpu);
    out->cpu = cpu->index;
    out->pc = cpu->insn_pc;
    out->icount = cpu->icount;
    out->hart = b ? b->name : NULL;
    out->machine = x->machine_name;
    return true;
}

/* Whether a stop is of the hart that ran: what it did, or what was asked for in its turn. A
 * bound reached, a deadlock and a storm of timers are of the machine. */
static bool of_a_hart(uam_stop_reason r)
{
    switch (r) {
    case UAM_STOP_NONE:
    case UAM_STOP_INSN_LIMIT:
    case UAM_STOP_TIME_LIMIT:
    case UAM_STOP_DEADLOCK:
    case UAM_STOP_LIVELOCK:
    case UAM_STOP_RESET:
        return false;
    default:
        return true;
    }
}

uam_stop_reason uam_run_harts(uam_run *x, uint64_t max_insns)
{
    /* A run inside a call's handler would run the call again, without end. */
    if (__builtin_expect(x->in_run, 0) && uam_run_in_call(x)) {
        uam_log(UAM_LOG_ERROR, "calls", "the handler of a call runs its machine: the hart goes "
                "on when it returns (calls.h)");
        return UAM_STOP_ERROR;
    }
    for (uint32_t i = 0; i < x->n_harts; i++) {
        uam_exec *e = x->harts[i];
        e->fault_stop = false;     /* requests from outside a run are dropped */
        e->fault_stop_pc = NULL;
        e->n_calls = 0;
#if UAM_RUN_CYCLES
        e->hold = 0;               /* uam_run_hold: this run's */
#endif
    }
    const bool was_in_run = x->in_run;
    x->in_run = true;
    x->sched->ran_to = UINT64_MAX;
    uam_origin_fn prev_fn;
    void *prev_ctx;
    uam_origin_set_provider(exec_origin, x, &prev_fn, &prev_ctx);
    x->ended_by = NULL;
    uam_stop_reason r;
    if (x->n_harts > 1) {
        r = run_smp(x, max_insns);
#if !UAM_RUN_CYCLES
        /* passive timers (clock.h) of the ticks complete as the run returns (never in rounds
         * of time: a pause inside a turn is no point between turns) */
        uam_sched_run_passive_before(x->sched, uam_sched_now(x->sched));
#endif
    } else {
        uam_cpu *cpu = x->harts[0]->cpu;
        uint64_t before = cpu->icount;
        run_on(x, cpu);
        r = run_loop(x->harts[0], max_insns ? cpu->icount + max_insns : UINT64_MAX, time_limit(x),
                     false);
        uam_sched_run_passive_before(x->sched, uam_sched_now(x->sched));
        run_on(x, NULL);
        x->retired += cpu->icount - before;
        x->ended_by = cpu;
    }
    if (!of_a_hart(r))
        x->ended_by = NULL;
    /* A run that ended between an access and the call it asked for: no request outlives
     * its run (the caller may restore a snapshot next). The run stops as it was going to. */
    for (uint32_t i = 0; i < x->n_harts; i++) {
        uam_exec *e = x->harts[i];
        if (e->n_calls)
            called(e);
    }
    x->in_run = was_in_run;
    /* what is due at the limit is on time yet (uam_sched_on_time) */
    x->sched->ran_to = x->max_time && uam_sched_now(x->sched) > x->max_time ? x->max_time : UINT64_MAX;
    for (uint32_t i = 0; !x->in_run && i < x->n_harts; i++)
        uam_tcache_reap(&x->harts[i]->tc);   /* nothing retired outlives the run */
    uam_origin_set_provider(prev_fn, prev_ctx, NULL, NULL);
    return r;
}
