/*
 * jit.c - The host-independent part of the native-code backend (jit.h, jit_impl.h).
 *
 * The runtime context and the C bridges native code calls; the analyses every block
 * goes through before a host's code generator (jit_x86.c, jit_a64.c) emits it; the code
 * arena; and block linking. test_jitdiff checks that the backend agrees with the
 * interpreter.
 *
 * The arena is one anonymous mapping. On Linux it is readable, writable and executable.
 * On macOS it is a MAP_JIT mapping, which a thread sees either writable or executable:
 * the writes made here (placing a block, linking a slot) open it for writing around
 * them (arena_write), and no code runs meanwhile. After placing code, the host's
 * instruction cache is made coherent with it (arena_sync); slots are data, read by
 * loads, so linking one needs no such step.
 */
#include "jit_impl.h"
#include "uam/machine_core.h"

#if !defined(UAM_JIT_HOST)

uam_jit *uam_jit_create(uam_exec *x) { (void)x; return NULL; }
void     uam_jit_destroy(uam_jit *j) { (void)j; }
void     uam_jit_set_helper_calls(uam_jit *j, uint64_t *counts) { (void)j; (void)counts; }
bool     uam_jit_compile(uam_jit *j, uam_block *blk) { (void)j; blk->backend = UAM_JIT_INTERP; return true; }
void     uam_jit_run(uam_jit *j, const uam_block *blk, uint64_t *t, uam_jit_chain *c,
                     uam_block_result *r)
{ (void)j; (void)blk; (void)t; (void)c; (void)r; }
void     uam_jit_run_cycles(uam_jit *j, const uam_block *blk, uint64_t *t, uam_jit_chain *c,
                            uam_block_result *r)
{ (void)j; (void)blk; (void)t; (void)c; (void)r; }
void     uam_jit_chain_refill(uam_jit *j, uint64_t limit, uint32_t cap)
{ (void)j; (void)limit; (void)cap; }
unsigned uam_jit_fnative(const uam_jit *j) { (void)j; return 0; }
void     uam_jit_fp_count(uam_jit *j) { (void)j; }
uint64_t uam_jit_fp_cold(const uam_jit *j) { (void)j; return 0; }
unsigned uam_jit_vlevel(const uam_jit *j) { (void)j; return UAM_JIT_V_CALLS; }
void     uam_jit_vops(const uam_jit *j, unsigned long *native, unsigned long *called)
{
    (void)j;
    *native = *called = 0;
}

#else

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread.h>
#endif

#include "../ir/ir_eval.h"
#include "execops.h"
#include "uam/sched.h"
#include "uam/hot.h"

/* ---- C bridges ----------------------------------------------------------------- */

/* After a bridge: if the bus mapping, the timer queue or the privilege level changed,
 * the run loop has work to do (data-TLB flush, a new deadline, blocks translated at the
 * new level) before the next block, so stop chaining. A helper may change cpu->priv
 * without an exit request (an exception return); a timer armed earlier usually
 * requests an exit too (the machine's scheduler kick). */
UAM_HOT("30_jit")
static void chain_check(uam_jit_ctx *jc)
{
    if (jc->cpu->bus->direct_gen != jc->dgen || jc->cpu->bus->write_gen != jc->wgen
        || jc->cpu->priv != jc->priv
        || uam_sched_next(jc->sched) != jc->next_when) {
        jc->chain_budget -= jc->chain_left;   /* keeps the hop count */
        jc->chain_left = 0;
    }
}

/* A cycle translation's chain that spent its hop budget under the instruction bound by
 * whole blocks (run.c, bound_by_blocks; uam_jit_chain_refill). The run loop would come
 * round only to give it the next budget, so it is given here, by the same rule: as many
 * blocks as fit whole before the limit at the size of the largest block the hart has
 * translated (none is translated while native code runs), within what the host poll
 * allows. Not where chain_check would stop the chain: a bridge of the last block may
 * have stopped it with no hop left to take back, which leaves no trace in the budget
 * (of what it checks, the generations only grow, and a timer armed and gone again or a
 * level left and taken back leave the run loop nothing to do). The instruction count
 * is settled at an exit (cpu->icount). */
int jit_br_refill(uam_jit_ctx *jc)
{
    uam_jit *j = (uam_jit *)(void *)((char *)jc - offsetof(uam_jit, jc));
    const uam_cpu *cpu = jc->cpu;
    if (!j->refill_cap || cpu->icount >= j->refill_limit
        || cpu->bus->direct_gen != jc->dgen || cpu->bus->write_gen != jc->wgen
        || cpu->priv != jc->priv || uam_sched_next(jc->sched) != jc->next_when)
        return 0;
    const uint32_t g = j->x->max_guest;
    uint64_t k = (j->refill_limit - cpu->icount) / (g ? g : 1);
    if (k > j->refill_cap)
        k = j->refill_cap;
    if (!k)
        return 0;
    j->refill_cap -= (uint32_t)k;
    jc->chain_left = (uint32_t)k;
    jc->chain_budget += (uint32_t)k;
    return 1;
}

static int jit_fault(uam_jit_ctx *jc, uam_status st, uint64_t addr, uint32_t xf, bool store)
{
    uam_block_result *r = &jc->res;
    r->kind = UAM_BR_FAULT;
    r->pc = jc->site->pc;
    r->exc.kind = uam_execops_fault_kind(st, store);
    r->exc.flags = jc->site->cont ? UAM_EXC_F_CONT : 0;
    r->exc.pc = jc->site->pc;
    r->exc.parent_pc = jc->site->parent_pc;
    r->exc.cause = xf;
    r->exc.tval = addr;
    return 1;
}

/*
 * After a successful access, cache the page in the data-TLB so later accesses to it
 * take the inline fast path. Only RAM (both directions) and ROM (reads) are cached:
 * their host bytes are stable for the current generation, and the whole page must be
 * owned by one region and unwatched (uam_bus_page_host enforces both). A RAM page that
 * holds translated code goes into the write set tagged DTLB_CODE, with its code-line
 * mask in jc->clines: stores to it stay inline only where they miss the code. Device
 * and ROMD pages are never cached. On a hart whose caches are kept (cpu.h, dtlb_scope) the
 * answer's scope is noted beside the entry.
 */
UAM_HOT("30_jit")
static void dtlb_fill(uam_jit_ctx *jc, uint64_t addr, uint32_t flags, unsigned size, bool write)
{
    uam_cpu *cpu = jc->cpu;
    if (flags & (UAM_ACC_PHYS | UAM_ACC_UNPRIV))
        return;   /* fast path only models the ordinary translation regime */
    if (!jc->dtlb_ok || cpu->priv != jc->dtlb_priv || jc->dtlb_set == UAM_DTLB_SETS)
        return;   /* the level changed in this block (its set is not known here), or no set */
    uint64_t pa;
    uint32_t xf = 0;
    unsigned shift, scope;
    if (uam_execops_xlate_shift(cpu, addr, write ? UAM_XLATE_STORE : UAM_XLATE_LOAD,
                                flags & ~UAM_ACC_ALIGNED, size, &pa, &xf, &shift, &scope) != UAM_OK)
        return;
    const uam_region *r = uam_bus_find(cpu->bus, pa);
    if (!r || (r->kind != UAM_REGION_RAM && !(r->kind == UAM_REGION_ROM && !write)))
        return;
    const uint64_t *lines = NULL;
    uint8_t *h = write ? uam_bus_page_host_code(cpu->bus, pa, &lines)
                       : uam_bus_page_host(cpu->bus, pa, false);
    if (!h)
        return;
    uint64_t vpage = addr >> UAM_PAGE_SHIFT;
    unsigned idx = (unsigned)vpage & (UAM_DTLB_SIZE - 1);
    uint64_t base = (uint64_t)(uintptr_t)h - (vpage << UAM_PAGE_SHIFT);
    const unsigned s = jc->dtlb_set;
    jc->stats->jit_dtlb_fills++;
    cpu->dtlb_clean &= (uint8_t)~(1u << s);
    if (shift > cpu->dtlb_shift[s])
        cpu->dtlb_shift[s] = (uint8_t)shift;   /* a page invalidation drops its whole unit */
    if (__builtin_expect(cpu->dtlb_scope != NULL, 0))   /* a kept hart: the entry's scope */
        uam_cpu_keep_note(cpu, s, write, idx, scope);
    if (write) {
        *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_WT, idx) = lines ? vpage | DTLB_CODE : vpage;
        *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_WB, idx) = base;
        jc->clines[s][idx] = lines;
    } else {
        *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_RT, idx) = vpage;
        *uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_RB, idx) = base;
    }
}

/* The data-TLB set of privilege class c (see uam_jit), or -1 if it has none and `give`
 * is false; given now if `give`. */
static int dtlb_set_of(uam_jit *j, unsigned c, bool give)
{
    for (unsigned k = 0; k < j->n_dtlb_class; k++)
        if (j->dtlb_class[k] == c)
            return j->dtlb_class_set[k];
    if (j->n_dtlb_class == DTLB_CLASSES)
        return (int)(c % UAM_DTLB_SETS);
    if (!give)
        return -1;
    unsigned s = 0;
    for (unsigned t = 1; t < UAM_DTLB_SETS; t++)
        if (j->dtlb_used[t] < j->dtlb_used[s])
            s = t;
    j->dtlb_used[s] = ++j->dtlb_clock;   /* the next new class takes another */
    j->dtlb_class[j->n_dtlb_class] = c;
    j->dtlb_class_set[j->n_dtlb_class++] = (uint8_t)s;
    j->jc.dtlb_ok = false;   /* uam_jit_run enters it before native code probes it */
    return (int)s;
}

static unsigned dtlb_class(const uam_cpu *cpu, unsigned priv)
{
    return cpu->isa->xlate_class ? cpu->isa->xlate_class(priv) : priv;
}

unsigned jit_dset(uam_jit *j)
{
    if (j->dset < 0)
        j->dset = dtlb_set_of(j, dtlb_class(j->x->cpu, j->x->cpu->priv), true);
    return (unsigned)j->dset;
}

/* Native code is about to run at cpu->priv: the set of its class, if it has one, must
 * hold that class's entries (flushed if another class's), and fills go there. A class
 * without a set has compiled no inline probe: nothing to fill. */
static void dtlb_enter(uam_jit *j)
{
    uam_cpu *cpu = j->x->cpu;
    const unsigned c = dtlb_class(cpu, cpu->priv);
    const int set = dtlb_set_of(j, c, false);
    j->jc.dtlb_priv = cpu->priv;
    j->jc.dtlb_ok = true;
    j->jc.dtlb_set = set < 0 ? UAM_DTLB_SETS : (unsigned)set;
    if (set < 0)
        return;
    const unsigned s = (unsigned)set;
    if (!(j->dtlb_owned & 1u << s) || j->dtlb_owner[s] != c) {
        if (!(cpu->dtlb_clean & 1u << s)) {
            uam_cpu_dtlb_flush_set(cpu, s);
            if (cpu->dtlb_scope)   /* a kept hart: its lists of the set go too */
                uam_cpu_keep_set_flushed(cpu, s);
            cpu->dtlb_flushes++;
            j->x->stats.jit_dtlb_handoffs++;
        }
        j->dtlb_owner[s] = c;
        j->dtlb_owned |= (uint8_t)(1u << s);
    }
    j->dtlb_used[s] = ++j->dtlb_clock;
}

UAM_HOT("30_jit")
int jit_br_load(uam_jit_ctx *jc, uint64_t addr, uint32_t flags, uint32_t size)
{
    uint32_t xf = 0;
    uint64_t fva;
    jc->cpu->insn_pc = jc->site->pc;
    uam_status st = uam_execops_load(jc->cpu, addr, flags, size, &jc->scratch, &xf, &fva);
    jc->stats->jit_load_calls++;
    chain_check(jc);
    if (st != UAM_OK)
        return jit_fault(jc, st, fva, xf, false);
    if (!(flags & UAM_ACC_X))
        dtlb_fill(jc, addr, flags, size, false);
    return 0;
}

UAM_HOT("30_jit")
int jit_br_store(uam_jit_ctx *jc, uint64_t addr, uint64_t val, uint32_t flags, uint32_t size)
{
    uint32_t xf = 0;
    uint64_t fva;
    jc->cpu->insn_pc = jc->site->pc;
    uam_status st = uam_execops_store(jc->cpu, addr, val, flags, size, &xf, &fva);
    jc->stats->jit_store_calls++;
    chain_check(jc);
    if (st != UAM_OK)
        return jit_fault(jc, st, fva, xf, true);
    dtlb_fill(jc, addr, flags, size, true);
    return 0;
}

int jit_br_store_x(uam_jit_ctx *jc, uint64_t addr, uint64_t val, uint32_t flags, uint32_t size)
{
    uint32_t xf = 0;
    bool ok = false;
    uint64_t fva;
    jc->cpu->insn_pc = jc->site->pc;
    uam_status st = uam_execops_store_x(jc->cpu, addr, val, flags, size, &ok, &xf, &fva);
    chain_check(jc);
    if (st != UAM_OK)
        return jit_fault(jc, st, fva, xf, true);
    jc->scratch = ok;
    return 0;
}

int jit_br_rmw(uam_jit_ctx *jc, uint64_t addr, uint64_t b, uint64_t c, uint32_t flags,
               uint32_t packed)
{
    uint32_t xf = 0;
    const bool cas = (packed & 0xff) == UAM_OP_CAS;
    jc->cpu->insn_pc = jc->site->pc;
    uam_status st = uam_execops_rmw(jc->cpu, cas, (uam_amo_op)((packed >> 8) & 0xff), addr, b, c,
                                    flags, (packed >> 16) & 0xff, &jc->scratch, &xf);
    chain_check(jc);
    return st == UAM_OK ? 0 : jit_fault(jc, st, addr, xf, true);
}

static int jit_fault_simple(uam_jit_ctx *jc, uam_exc_kind kind, uint64_t tval)
{
    uam_block_result *r = &jc->res;
    r->kind = UAM_BR_FAULT;
    r->pc = jc->site->pc;
    r->exc.kind = kind;
    r->exc.flags = jc->site->cont ? UAM_EXC_F_CONT : 0;
    r->exc.pc = jc->site->pc;
    r->exc.parent_pc = jc->site->parent_pc;
    r->exc.cause = 0;
    r->exc.tval = tval;
    return 1;
}

UAM_HOT("30_jit")
int jit_br_sysrd(uam_jit_ctx *jc, uint32_t id)
{
    uint64_t v = 0;
    uam_cpu *cpu = jc->cpu;
    cpu->insn_pc = jc->site->pc;
    uam_status st = cpu->isa->sysreg_read(cpu, id, &v);
    uam_cpu_observe_sysreg(cpu, id, false, v, st);
    chain_check(jc);
    if (st != UAM_OK)
        return jit_fault_simple(jc, UAM_EXC_SYSREG, id);
    jc->scratch = v;
    return 0;
}

UAM_HOT("30_jit")
int jit_br_syswr(uam_jit_ctx *jc, uint32_t id, uint64_t val)
{
    uam_cpu *cpu = jc->cpu;
    cpu->insn_pc = jc->site->pc;
    uam_status st = cpu->isa->sysreg_write(cpu, id, val);
    uam_cpu_observe_sysreg(cpu, id, true, val, st);
    chain_check(jc);
    return st == UAM_OK ? 0 : jit_fault_simple(jc, UAM_EXC_SYSREG, id);
}

/* Arguments and result masked to their declared widths, as the interpreter does. */
UAM_HOT("30_jit")
int jit_br_helper(uam_jit_ctx *jc, uint32_t id, uint64_t a, uint64_t b, uint64_t c)
{
    const uam_helper_desc *hd = &jc->helpers->desc[id];
    const uint64_t args[3] = { a, b, c };
    uint64_t v[3] = { 0, 0, 0 };
    for (unsigned k = 0; k < hd->n_args; k++)
        v[k] = args[k] & uam_mask(hd->arg_width[k]);
    uam_status st = UAM_OK;
    jc->cpu->insn_pc = jc->site->pc;
    if (jc->helper_calls)   /* uam_machine_count_helpers */
        jc->helper_calls[id]++;
    uint64_t r = hd->fn(jc->cpu, v[0], v[1], v[2], &st);
    chain_check(jc);
    if (st != UAM_OK)
        return jit_fault_simple(jc, UAM_EXC_HELPER, id);
    jc->scratch = hd->result_width ? r & uam_mask(hd->result_width) : 0;
    return 0;
}

void jit_br_cmplog(struct uam_cmp_state *s, uint64_t packed, uint64_t a, uint64_t b)
{
    uam_cmp_note(s, (uint32_t)packed, (uint32_t)(packed >> 32), a, b);
}

void jit_br_frame(struct uam_frame_state *s, uint64_t flags, uint64_t a, uint64_t c)
{
    if (flags & UAM_FRAME_CALL)
        uam_frame_call(s, a, c);
    else if (flags & UAM_FRAME_RET)
        uam_frame_ret(s, a, c);
    else
        uam_frame_eret(s);
}

uint64_t jit_br_eval(uam_jit_ctx *jc, uint32_t packed, uint64_t x, uint64_t y, uint64_t z)
{
    uint64_t out = 0;
    jc->stats->jit_eval_calls++;
    uam_ir_eval_pure((uam_opcode)(packed & 0xff), (packed >> 8) & 0xff, x, y, z,
                     (packed >> 16) & 0xff, &out);
    return out;
}

/* ---- compiler support ---------------------------------------------------------- */

/* The names of the F profile's entry points (uam/fp_call.h), as uam_fpj_entry picks them:
 * [w64][rf32][report] of the ops rounded like FADD, [w64][report] of the others. */
#define FPJ_ROUNDED(o)                                                                  \
    { { { "uam_fpj_" o "32", "uam_fpj_" o "32_r" }, { NULL, NULL } },                   \
      { { "uam_fpj_" o "64", "uam_fpj_" o "64_r" }, { "uam_fpj_" o "64s", "uam_fpj_" o "64s_r" } } }
#define FPJ_PAIR(o) { { "uam_fpj_" o "32", "uam_fpj_" o "32_r" }, { "uam_fpj_" o "64", "uam_fpj_" o "64_r" } }
static const char *const fpj_rounded[6][2][2][2] = {
    FPJ_ROUNDED("add"), FPJ_ROUNDED("sub"), FPJ_ROUNDED("mul"), FPJ_ROUNDED("div"),
    FPJ_ROUNDED("sqrt"), FPJ_ROUNDED("fma"),
};
static const char *const fpj_pair[4][2][2] = {
    FPJ_PAIR("cvt"), FPJ_PAIR("toi"), FPJ_PAIR("fromi"), FPJ_PAIR("cmp"),
};
/* [op][w64] of an op with UAM_F_XBITS (uam_fpj_*_x), in the order of the F opcodes */
#define FPJ_X(o) { "uam_fpj_" o "32_x", "uam_fpj_" o "64_x" }
static const char *const fpj_x[10][2] = {
    FPJ_X("add"), FPJ_X("sub"), FPJ_X("mul"), FPJ_X("div"), FPJ_X("sqrt"), FPJ_X("fma"),
    FPJ_X("cvt"), FPJ_X("toi"), FPJ_X("fromi"), FPJ_X("cmp"),
};
#undef FPJ_X
#undef FPJ_PAIR
#undef FPJ_ROUNDED

void jit_fop_args(const uam_block *blk, uint32_t i, jit_fop *f)
{
    const uam_insn *in = &blk->insn[i];
    const uam_opcode op = (uam_opcode)in->op;
    const unsigned W = in->width, wi = W == 64;
    const unsigned r = (in->aux & UAM_F_REPORT) != 0, s = (in->aux & UAM_F_RF32) != 0;
    f->fn = uam_fpj_entry(op, W, in->aux);
    f->a = in->a;
    f->b = in->b;
    f->c = op == UAM_OP_FMA ? in->c : UAM_REF_NONE;
    f->env = op == UAM_OP_FMA ? blk->insn[i - 1].a : in->c;
    f->aw = op == UAM_OP_FFROMI ? ((in->aux & UAM_F_I64) ? 64 : 32) : W;
    f->bw = op == UAM_OP_FTOI ? uam_fop_dst_width(op, W, in->aux) : W;
    if (in->aux & UAM_F_XBITS) {
        _Static_assert(UAM_OP_FSUB == UAM_OP_FADD + 1 && UAM_OP_FMUL == UAM_OP_FADD + 2
                       && UAM_OP_FDIV == UAM_OP_FADD + 3 && UAM_OP_FSQRT == UAM_OP_FADD + 4
                       && UAM_OP_FMA == UAM_OP_FADD + 5 && UAM_OP_FCVT == UAM_OP_FADD + 6
                       && UAM_OP_FTOI == UAM_OP_FADD + 7 && UAM_OP_FFROMI == UAM_OP_FADD + 8
                       && UAM_OP_FCMP == UAM_OP_FADD + 9, "the F opcodes' order");
        f->name = fpj_x[op - UAM_OP_FADD][wi];
        return;
    }
    switch (op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
    case UAM_OP_FSQRT: case UAM_OP_FMA: {
        static const uam_opcode order[6] = { UAM_OP_FADD, UAM_OP_FSUB, UAM_OP_FMUL, UAM_OP_FDIV,
                                             UAM_OP_FSQRT, UAM_OP_FMA };
        unsigned k = 0;
        while (order[k] != op)
            k++;
        f->name = fpj_rounded[k][wi][s][r];
        break;
    }
    case UAM_OP_FCVT:
        f->name = (in->aux & UAM_F_EXACT) ? "uam_fpj_widen32" : fpj_pair[0][wi][r];
        break;
    case UAM_OP_FTOI:   f->name = fpj_pair[1][wi][r]; break;
    case UAM_OP_FFROMI: f->name = fpj_pair[2][wi][r]; break;
    case UAM_OP_FCMP:   f->name = fpj_pair[3][wi][r]; break;
    case UAM_OP_FCLASS: f->name = wi ? "uam_fpj_class64" : "uam_fpj_class32"; break;
    default:            f->name = NULL; break;
    }
}

static const char *const mark_name[] = { "prologue", "op", "imark-pc", "slow", "chain", "stub",
                                         "epilogue", "slots", "replay", "code-st" };

void jit_mark(uam_jit *j, unsigned kind, uint32_t idx)
{
    if (!j->opmap)
        return;
    if (j->n_marks == j->cap_marks) {
        uint32_t cap = j->cap_marks ? 2 * j->cap_marks : 256;
        jit_opmark *m = realloc(j->marks, sizeof(*m) * cap);
        if (!m)
            return;
        j->marks = m;
        j->cap_marks = cap;
    }
    j->marks[j->n_marks++] = (jit_opmark){ (uint32_t)j->n, idx, (uint8_t)kind };
}

void jit_reloc(uam_jit *j, size_t at, const char *name)
{
    if (!j->code_out || j->n > CBUF_MAX)
        return;
    if (j->n_relocs == j->cap_relocs) {
        uint32_t cap = j->cap_relocs ? 2 * j->cap_relocs : 64;
        struct jit_reloc *r = realloc(j->relocs, sizeof(*r) * cap);
        if (!r)
            return;   /* the file then shows the address bytes: a difference, not a crash */
        j->relocs = r;
        j->cap_relocs = cap;
    }
    j->relocs[j->n_relocs++] = (struct jit_reloc){ at, j->n - at, name };
}

bool jit_grow(uam_jit *j, void *p, uint32_t *cap, uint32_t need, size_t size)
{
    if (need <= *cap)
        return true;
    uint32_t ncap = *cap ? 2 * *cap : 16;
    while (ncap < need)
        ncap *= 2;
    void *n = realloc(*(void **)p, size * ncap);
    if (!n) {
        j->overflow = true;
        return false;
    }
    *(void **)p = n;
    *cap = ncap;
    return true;
}

bool jit_const_slow(uint64_t addr, unsigned size, unsigned flags)
{
    return (size > 1 && (addr & (UAM_PAGE_SIZE - 1)) > UAM_PAGE_SIZE - size)
        || ((flags & UAM_ACC_ALIGNED) && (addr & (size - 1)));
}

bool jit_site_ref(uam_jit *j, size_t pos)
{
    if (!j->cur_emitted) {
        if (!jit_grow(j, &j->sites, &j->cap_sites, j->n_sites + 1, sizeof(jit_site)))
            return false;
        j->sites[j->n_sites++] = j->cur;
        j->cur_emitted = true;
    }
    if (!jit_grow(j, &j->site_refs, &j->cap_site_refs, j->n_site_refs + 1, sizeof(*j->site_refs)))
        return false;
    j->site_refs[j->n_site_refs].pos = pos;
    j->site_refs[j->n_site_refs].site = j->n_sites - 1;
    j->n_site_refs++;
    return true;
}

void jit_stub_add(uam_jit *j, const uam_block *blk, size_t pos, uint64_t pc, uint32_t i)
{
    if (!jit_grow(j, &j->stubs, &j->cap_stubs, j->n_stubs + 1, sizeof(*j->stubs)))
        return;
    j->stubs[j->n_stubs].pos = pos;
    j->stubs[j->n_stubs].pc = pc;
    j->stubs[j->n_stubs].i = i;
    j->stubs[j->n_stubs].snap = j->n_snaps;
    const unsigned nr = jit_insn_reads(j, blk, i);   /* the replay's reads */
    if (nr && jit_grow(j, &j->snaps, &j->cap_snaps, j->n_snaps + nr, sizeof(jit_snap)))
        for (unsigned e = 0; e < nr; e++)
            j->snaps[j->n_snaps++] = (jit_snap){ j->rd[e], j->reg_of[j->rd[e]] };
    j->stubs[j->n_stubs].n_snap = j->n_snaps - j->stubs[j->n_stubs].snap;
    j->stubs[j->n_stubs].ck = j->ck;
    j->n_stubs++;
}

/* Each entry swaps the temp's register now with the one it had at the IMARK, so doing it
 * twice, the second time in reverse (a temp may repeat), restores the allocation. */
void jit_stub_regs(uam_jit *j, uint32_t k, bool enter)
{
    jit_snap *sn = &j->snaps[j->stubs[k].snap];
    const uint32_t n = j->stubs[k].n_snap;
    for (uint32_t c = 0; c < n; c++) {
        const uint32_t e = enter ? c : n - 1 - c;
        const int8_t r = j->reg_of[sn[e].t];
        j->reg_of[sn[e].t] = sn[e].reg;
        sn[e].reg = r;
    }
}

/* ---- register allocation ---------------------------------------------------------
 *
 * Temps are block-local SSA values that no one sees after the block, so they can live
 * in host registers. A linear scan in instruction order: before an op's code, jit_ra_dst
 * picks the register its result goes to - a free one, or one whose temp the op itself
 * reads for the last time, so that the op computes in place and no move follows it (or,
 * with none of either, the one whose temp is read furthest in the future, storing that
 * temp to its slot in jc->temps, or none: the new temp stays in its slot if it is read
 * later than all of them) - and after it jit_ra_def binds the temp to that register; a
 * register is freed after its temp's last read. A temp once stored is never stored
 * again (SSA), so a spilled temp is simply read from memory from then on. The register
 * of a guarded op's result is picked before the guard's branch and bound after its
 * paths join, and calls save and restore the live call-clobbered registers, so the
 * allocation is the same on every path.
 * A deferred PUT or a cold op (jit_defer_analyze) reads nothing where it stands; instead
 * the values a replay needs - the writes' values and guards, the operands of the cold
 * ops it recomputes - are read at every soft point that replays them, so they stay
 * live up to the last. Cold temps are never in a register: a replay computes them into
 * their slots. */

/* A temp only cold ops and deferred PUTs read, computed by the replays that need it. */
static bool cold_temp(const uam_jit *j, uam_ref t)
{
    return j->def_of[t] != NO_TEMP && j->cold[j->def_of[t]];
}

/* Append the temp operands of `in` that are not cold to out[]. */
static unsigned push_reads(const uam_jit *j, const uam_insn *in, bool guard_and_a_only,
                           uam_ref *out, unsigned n)
{
    const uam_ref refs[4] = { in->guard, in->a, in->b, in->c };
    for (unsigned k = 0; k < (guard_and_a_only ? 2u : 4u); k++)
        if (!uam_ref_is_none(refs[k]) && !uam_ref_is_imm(refs[k]) && !cold_temp(j, refs[k]))
            out[n++] = refs[k];
    return n;
}

/* The temps insn i reads: its operands (none for a deferred PUT or a cold op), then
 * those of each cold op and write its replay recomputes and replays. The room in j->rd
 * is max_reads(j, i). */
unsigned jit_insn_reads(const uam_jit *j, const uam_block *blk, uint32_t i)
{
    uam_ref *out = j->rd;
    unsigned n = 0;
    if (!j->dfr[i] && !j->cold[i]) {
        /* An FMA reads the operand of the FENV right before it (its environment) and the
         * FENV, which emits nothing, reads nothing: so that operand stays live up to the
         * FMA. Neither takes a guard, so an FMA reads at most 4. */
        const uam_insn *in = &blk->insn[i];
        if (in->op != UAM_OP_FENV)
            n = push_reads(j, in, false, out, n);
        if (in->op == UAM_OP_FMA)
            n = push_reads(j, &blk->insn[i - 1], true, out, n);
    }
    for (uint32_t e = j->clo_start[i]; e < j->clo_start[i + 1]; e++)
        n = push_reads(j, &blk->insn[j->clo_list[e]], false, out, n);
    for (uint32_t e = j->obs_start[i]; e < j->obs_start[i + 1]; e++)
        n = push_reads(j, &blk->insn[j->obs_list[e]], true, out, n);
    return n;
}

/* Reads of one insn at most: 4 operands, 4 per recomputed cold op, 2 per write. */
static unsigned max_reads(const uam_jit *j, uint32_t i)
{
    return 4 + 4 * (j->clo_start[i + 1] - j->clo_start[i])
             + 2 * (j->obs_start[i + 1] - j->obs_start[i]);
}

bool jit_ra_begin(uam_jit *j, const uam_block *blk)
{
    const uint32_t nt = blk->n_temp ? blk->n_temp : 1;
    if (nt + 1 > j->cap_temp) {
        uint32_t cap = nt + 1;
        int8_t *r = realloc(j->reg_of, cap);
        if (r) j->reg_of = r;
        uint8_t *m = realloc(j->in_mem, cap);
        if (m) j->in_mem = m;
        uint32_t *l = realloc(j->last_use, sizeof(uint32_t) * cap);
        if (l) j->last_use = l;
        uint32_t *s = realloc(j->use_start, sizeof(uint32_t) * cap);
        if (s) j->use_start = s;
        uint32_t *c = realloc(j->use_cur, sizeof(uint32_t) * cap);
        if (c) j->use_cur = c;
        if (!r || !m || !l || !s || !c)
            return false;
        j->cap_temp = cap;
    }
    uint32_t n_use = 0, max = 4;
    for (uint32_t i = 0; i < blk->n_insn; i++)
        if (max_reads(j, i) > max)
            max = max_reads(j, i);
    if (max > j->cap_rd) {
        uam_ref *r2 = realloc(j->rd, sizeof(uam_ref) * max);
        if (!r2)
            return false;
        j->rd = r2;
        j->cap_rd = max;
    }
    const uam_ref *rd = j->rd;
    memset(j->use_start, 0, sizeof(uint32_t) * (nt + 1));
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        unsigned n = jit_insn_reads(j, blk, i);
        for (unsigned k = 0; k < n; k++)
            j->use_start[rd[k] + 1]++;
        n_use += n;
    }
    if (n_use > j->cap_use) {
        uint32_t *u = realloc(j->use_pos, sizeof(uint32_t) * n_use);
        if (!u)
            return false;
        j->use_pos = u;
        j->cap_use = n_use;
    }
    for (uint32_t t = 0; t < nt; t++)
        j->use_start[t + 1] += j->use_start[t];
    memcpy(j->use_cur, j->use_start, sizeof(uint32_t) * nt);
    for (uint32_t i = 0; i < blk->n_insn; i++) {   /* fill in insn order: sorted */
        unsigned n = jit_insn_reads(j, blk, i);
        for (unsigned k = 0; k < n; k++)
            j->use_pos[j->use_cur[rd[k]]++] = i;
    }
    for (uint32_t t = 0; t < nt; t++) {
        j->use_cur[t] = j->use_start[t];
        j->last_use[t] = j->use_start[t + 1] > j->use_start[t] ? j->use_pos[j->use_start[t + 1] - 1]
                                                               : NO_TEMP;
        j->reg_of[t] = -1;
        j->in_mem[t] = 0;
    }
    for (unsigned r = 0; r < MAX_HOST_REGS; r++)
        j->holder[r] = NO_TEMP;
    return true;
}

/* The first insn after the current one that reads temp t, or NO_TEMP. */
static uint32_t next_use(uam_jit *j, uint32_t t)
{
    while (j->use_cur[t] < j->use_start[t + 1] && j->use_pos[j->use_cur[t]] <= j->cur_i)
        j->use_cur[t]++;
    return j->use_cur[t] < j->use_start[t + 1] ? j->use_pos[j->use_cur[t]] : NO_TEMP;
}

void jit_ra_free_dead(uam_jit *j, const uam_block *blk)
{
    const uint32_t i = j->cur_i;
    const unsigned n = jit_insn_reads(j, blk, i);
    for (unsigned k = 0; k < n; k++) {
        uam_ref t = j->rd[k];
        if (j->reg_of[t] < 0 || j->last_use[t] > i)
            continue;
        j->holder[j->reg_of[t]] = NO_TEMP;
        j->reg_of[t] = -1;
    }
}

/* Can an insn's result go to pool register r: is it free, or does it hold a temp the
 * current insn reads for the last time? */
static bool reg_avail(const uam_jit *j, int r)
{
    const uint32_t t = j->holder[r];
    return t == NO_TEMP || j->last_use[t] <= j->cur_i;
}

int jit_ra_dst(uam_jit *j, uam_ref dst, int want0, int want1)
{
    if (j->last_use[dst] == NO_TEMP)
        return j->res_reg;                         /* never read */
    if (want0 >= 0 && reg_avail(j, want0))
        return want0;
    if (want1 >= 0 && reg_avail(j, want1))
        return want1;
    for (unsigned k = 0; k < j->n_pool; k++)
        if (j->holder[j->pool[k]] == NO_TEMP)
            return j->pool[k];
    for (unsigned k = 0; k < j->n_pool; k++)
        if (reg_avail(j, j->pool[k]))
            return j->pool[k];
    if (j->n_pool) {
        int victim = j->pool[0];
        uint32_t far = 0;
        for (unsigned k = 0; k < j->n_pool; k++) {
            uint32_t nu = next_use(j, j->holder[j->pool[k]]);
            if (nu >= far) {
                far = nu;
                victim = j->pool[k];
            }
        }
        if (far > next_use(j, dst)) {
            uint32_t t = j->holder[victim];
            if (!j->in_mem[t]) {
                jit_host_spill(j, t, victim);
                j->in_mem[t] = 1;
            }
            j->reg_of[t] = -1;
            j->holder[victim] = NO_TEMP;
            return victim;
        }
    }
    return j->res_reg;                             /* stays in its slot */
}

void jit_ra_def(uam_jit *j, uam_ref dst, int reg)
{
    if (j->last_use[dst] == NO_TEMP)
        return;                                    /* never read */
    if (reg == j->res_reg) {
        jit_host_spill(j, dst, reg);
        j->in_mem[dst] = 1;
        return;
    }
    j->holder[reg] = dst;
    j->reg_of[dst] = (int8_t)reg;
}

/* The stores change no allocation state, so this is also right on a path that is taken
 * only sometimes. */
void jit_ra_save(uam_jit *j, bool restore)
{
    for (unsigned k = j->pool_kept; k < j->n_pool; k++) {
        int r = j->pool[k];
        uint32_t t = j->holder[r];
        if (t == NO_TEMP || j->last_use[t] <= j->cur_i)
            continue;
        if (restore)
            jit_host_fill(j, t, r);
        else if (!j->in_mem[t])
            jit_host_spill(j, t, r);
    }
}

/* A cycle translation's dynamic cost of a constant under a guard that the EXIT right after
 * it has too (a taken branch's cycles): what it adds, to be added on that EXIT's way out
 * instead (each code generator's emit_chain, with the cost pending: the guard holds there
 * exactly when the COST would have added it, and nothing comes between), or 0. Only where
 * the two sums stay within an IMARK's cost (every code generator adds that as one
 * immediate). */
uint32_t jit_cost_folds(const uam_jit *j, const uam_block *blk, uint32_t i)
{
    const uam_insn *in = &blk->insn[i];
    if (!j->cyc || in->op != UAM_OP_COST || uam_ref_is_none(in->guard) || uam_ref_is_imm(in->guard)
        || !uam_ref_is_imm(in->a) || i + 1 >= blk->n_insn || j->dfr[i + 1] || j->cold[i + 1])
        return 0;
    const uam_insn *x = &blk->insn[i + 1];
    const uint64_t c = blk->imm[uam_ref_index(in->a)];
    if (x->op != UAM_OP_EXIT || x->guard != in->guard || !c
        || c > UAM_IMARK_COST_MAX - j->cp)
        return 0;
    return (uint32_t)c;
}

bool jit_fusable(const uam_jit *j, const uam_block *blk, uint32_t i)
{
    const uam_insn *in = &blk->insn[i];
    switch (in->op) {
    case UAM_OP_EQ: case UAM_OP_NE: case UAM_OP_ULT: case UAM_OP_ULE: case UAM_OP_SLT:
    case UAM_OP_SLE: case UAM_OP_CARRY: case UAM_OP_SCARRY: case UAM_OP_SBORROW:
        break;
    default:
        return false;
    }
    const uam_ref t = in->dst;
    if (j->use_start[t + 1] - j->use_start[t] != 1)
        return false;
    uint32_t k = i + 1;
    if (k < blk->n_insn && blk->insn[k].op == UAM_OP_IMARK && (blk->insn[k].flags & UAM_IMARK_CONT))
        k++;
    if (k >= blk->n_insn || j->dfr[k] || j->cold[k])   /* not emitted here */
        return false;
    const uam_insn *c = &blk->insn[k];
    return c->guard == t || (c->op == UAM_OP_SELECT && c->a == t && c->b != t && c->c != t);
}

/* ---- the host flags as a value (jit_impl.h, jit_hf) ----------------------------- */

static bool is_zero(const uam_block *blk, uam_ref r, unsigned w)
{
    return uam_ref_is_imm(r) && !(blk->imm[uam_ref_index(r)] & uam_mask(w));
}

/* UAM_JIT_NOFLAGS=1: every compare is its own (to tell this from another fault). Read
 * once per process; JITs on several threads may ask at once, so the answer is atomic. */
static int hf_off = -1;

bool jit_hf_cond(const jit_hf *hf, const uam_block *blk, const uam_insn *in, jit_hcond *c)
{
    int off = __atomic_load_n(&hf_off, __ATOMIC_RELAXED);
    if (off < 0) {
        const char *e = getenv("UAM_JIT_NOFLAGS");
        off = e && *e && *e != '0';
        __atomic_store_n(&hf_off, off, __ATOMIC_RELAXED);
    }
    if (off || hf->kind == HF_NONE || in->width != hf->w)
        return false;
    const uam_ref a = in->a, b = in->b;
    const bool same = a == hf->a && b == hf->b, swapped = a == hf->b && b == hf->a;
    const bool has_r = !uam_ref_is_none(hf->r);
    const bool r_zero = has_r && ((a == hf->r && is_zero(blk, b, hf->w))
                                  || (b == hf->r && is_zero(blk, a, hf->w)));
    switch (in->op) {
    case UAM_OP_EQ: case UAM_OP_NE:
        /* a == b is "a - b is zero"; of a sum only the result's own test is */
        if (!(r_zero || (hf->kind == HF_SUB && (same || swapped))))
            return false;
        *c = in->op == UAM_OP_EQ ? HC_EQ : HC_NE;
        return true;
    case UAM_OP_SLT:
        if (has_r && a == hf->r && is_zero(blk, b, hf->w)) {
            *c = HC_NEG;   /* r < 0 */
            return true;
        }
        /* fall through */
    case UAM_OP_SLE: case UAM_OP_ULE:
        if (hf->kind != HF_SUB || !(same || swapped))
            return false;
        *c = in->op == UAM_OP_SLT ? (same ? HC_SLT : HC_SGT)
           : in->op == UAM_OP_SLE ? (same ? HC_SLE : HC_SGE) : (same ? HC_ULE : HC_UGE);
        return true;
    case UAM_OP_ULT:
        if (hf->kind == HF_SUB && (same || swapped)) {
            *c = same ? HC_ULT : HC_UGT;
            return true;
        }
        /* a sum is below one of its operands exactly when it carried */
        if (hf->kind == HF_ADD && has_r && a == hf->r && (b == hf->a || b == hf->b)) {
            *c = HC_CARRY;
            return true;
        }
        return false;
    case UAM_OP_CARRY:
        if (hf->kind != HF_ADD || !(same || swapped))
            return false;
        *c = HC_CARRY;
        return true;
    case UAM_OP_SCARRY:
        if (hf->kind != HF_ADD || !(same || swapped))
            return false;
        *c = HC_OVF;
        return true;
    case UAM_OP_SBORROW:
        if (hf->kind != HF_SUB || !same)
            return false;
        *c = HC_OVF;
        return true;
    default:
        return false;
    }
}

bool jit_hf_wanted(const uam_jit *j, const uam_block *blk, uint32_t i)
{
    const uam_insn *p = &blk->insn[i];
    const jit_hf hf = { .kind = p->op == UAM_OP_SUB ? HF_SUB : HF_ADD, .w = p->width,
                        .a = p->a, .b = p->b, .r = p->dst };
    for (uint32_t k = i + 1; k < blk->n_insn; k++) {
        const uam_insn *in = &blk->insn[k];
        jit_hcond c;
        if (j->dfr[k] || j->cold[k])
            continue;   /* not emitted here: it neither reads nor disturbs the flags */
        if (jit_hf_cond(&hf, blk, in, &c))
            return true;
        switch (in->op) {   /* what leaves the flags alone, unguarded */
        case UAM_OP_ZEXT: case UAM_OP_GET: case UAM_OP_PUT:
            if (uam_ref_is_none(in->guard))
                continue;
            return false;
        default:
            return false;
        }
    }
    return false;
}

/* ---- deferred register writes (docs/jit-dead-puts-design.md) ----------------------
 *
 * A PUT that a later unguarded PUT of the same block overwrites before anything reads
 * it is not done where it stands. Between the two the block can still stop at a soft
 * point - an IMARK's interrupt/deadline check, a load or store's slow path - and there
 * the register file must be exact, so the writes still pending are replayed on that
 * point's cold path (the IMARK stop stub, before the bridge call), in program order.
 * The inline data-TLB path cannot observe the register file, so it skips them. At a hard
 * point (an exit, a C call that may read the register file, a breakpoint) nothing is
 * pending. Only ISA helpers write the register file behind the block's back, and they
 * are hard points, so a replay never undoes a write made since. A V op names the slots it
 * touches: it is a read of its sources, then a write of its destination done in place. The interpreter does
 * every write in place; where the difference could be seen, the two agree. */

enum { OK_NONE, OK_PUT, OK_GET, OK_VOP, OK_SOFT, OK_HARD };

static bool guard_false(const uam_block *blk, const uam_insn *in)
{
    return !uam_ref_is_none(in->guard) && uam_ref_is_imm(in->guard)
        && !(blk->imm[uam_ref_index(in->guard)] & 1);
}
bool jit_guard_temp(const uam_insn *in)
{
    return !uam_ref_is_none(in->guard) && !uam_ref_is_imm(in->guard);
}

/* A load or store that the code generator gives the inline data-TLB path. */
static bool mem_fast(const uam_block *blk, const uam_insn *in)
{
    if (in->flags & (UAM_ACC_X | UAM_ACC_PHYS | UAM_ACC_UNPRIV))
        return false;
    return !(uam_ref_is_imm(in->a)
             && jit_const_slow(blk->imm[uam_ref_index(in->a)] & uam_mask(blk->addr_width), in->width / 8,
                               in->flags));
}

/* What insn i is to the analysis. */
static uint8_t obs_kind(const uam_block *blk, const uam_insn *in, bool *first)
{
    if (guard_false(blk, in))
        return OK_NONE;   /* not emitted */
    switch ((uam_opcode)in->op) {
    case UAM_OP_PUT:
        return in->width >= 8 ? OK_PUT : OK_HARD;
    case UAM_OP_GET:
        return OK_GET;
    case UAM_OP_VOP:
        return OK_VOP;
    case UAM_OP_IMARK: {
        bool f = *first;
        *first = false;
        if (in->flags & UAM_IMARK_BREAK)
            return f ? OK_NONE : OK_HARD;
        return f || (in->flags & UAM_IMARK_CONT) ? OK_NONE : OK_SOFT;
    }
    case UAM_OP_LD:
    case UAM_OP_ST:
        return mem_fast(blk, in) ? OK_SOFT : OK_HARD;
    case UAM_OP_EXIT: case UAM_OP_TRAP: case UAM_OP_WAIT: case UAM_OP_SYSRD: case UAM_OP_SYSWR:
    case UAM_OP_HELPER: case UAM_OP_AMO: case UAM_OP_CAS:
        return OK_HARD;
    default:
        return OK_NONE;   /* pure ops, COV, FENCE; CMPLOG and FRAME call C with their operands only */
    }
}

/* Bits of the bytes [daux, daux + dlen) that [aux, aux + len) covers. */
static uint8_t cover(uint32_t daux, unsigned dlen, uint32_t aux, unsigned len)
{
    uint8_t m = 0;
    for (unsigned k = 0; k < dlen; k++)
        if (daux + k >= aux && daux + k < aux + len)
            m |= (uint8_t)(1u << k);
    return m;
}

#define CLO_MAX 32u   /* cold ops one replay may recompute (more: they stay on the fast path) */

/* A pure op that can be left out of the fast path and recomputed by a replay: inline
 * (no C call), unguarded, with a result. */
static bool cold_eligible(const uam_jit *j, const uam_block *blk, uint32_t i)
{
    const uam_insn *in = &blk->insn[i];
    const uam_opcode op = (uam_opcode)in->op;
    const uam_opinfo *oi = &uam_opinfo_table[op];
    return !j->forced[i] && op != UAM_OP_GET && oi->result != UAM_RK_NONE
        && !(oi->props & (UAM_P_EFFECT | UAM_P_GUARD | UAM_P_FAULT)) && jit_host_pure_inline(j, op)
        && uam_ref_is_none(in->guard) && !uam_ref_is_none(in->dst) && !uam_ref_is_imm(in->dst);
}

/* Append insn c to soft point i's cold list, unless it is there already. */
static bool clo_add(uam_jit *j, uint32_t c, uint32_t tag, uint32_t *nc)
{
    if (j->stamp[c] == tag)
        return true;
    j->stamp[c] = tag;
    if (!jit_grow(j, &j->clo_list, &j->cap_clo, *nc + 1, sizeof(uint32_t)))
        return false;
    j->clo_list[(*nc)++] = c;
    return true;
}

/* The cold ops of the deferred writes (j->dfr): a pure op is cold if every reader is a
 * deferred PUT or another cold op, so the fast path never needs its value. Each soft
 * point recomputes, before its replays and in program order, the cold ops its pending
 * writes depend on (j->clo_start / clo_list). A soft point that would recompute more
 * than CLO_MAX of them keeps them all on the fast path instead, and the pass starts over
 * (keeping ops hot only shrinks the other lists). */
static bool cold_analyze(uam_jit *j, const uam_block *blk)
{
    const uint32_t n = blk->n_insn, nt = blk->n_temp;
    for (;;) {
        memset(j->bad, 0, sizeof(uint32_t) * nt);
        memset(j->nread, 0, sizeof(uint32_t) * nt);
        for (uint32_t i = 0; i < n; i++) {
            const uam_insn *in = &blk->insn[i];
            const uam_ref refs[4] = { in->guard, in->a, in->b, in->c };
            for (unsigned k = 0; k < 4; k++)
                if (!uam_ref_is_none(refs[k]) && !uam_ref_is_imm(refs[k])) {
                    j->nread[refs[k]]++;
                    if (!j->dfr[i])
                        j->bad[refs[k]]++;
                }
        }
        for (uint32_t i = n; i-- > 0;) {   /* readers come after: decided already */
            j->cold[i] = 0;
            if (!cold_eligible(j, blk, i))
                continue;
            const uam_insn *in = &blk->insn[i];
            if (!j->nread[in->dst] || j->bad[in->dst])
                continue;
            j->cold[i] = 1;
            const uam_ref refs[3] = { in->a, in->b, in->c };
            for (unsigned k = 0; k < 3; k++)
                if (!uam_ref_is_none(refs[k]) && !uam_ref_is_imm(refs[k]))
                    j->bad[refs[k]]--;
        }

        bool over = false;
        uint32_t nc = 0;
        memset(j->stamp, 0, sizeof(uint32_t) * n);
        for (uint32_t i = 0; i < n; i++) {
            j->clo_start[i] = nc;
            const uint32_t first = nc, tag = i + 1;
            for (uint32_t e = j->obs_start[i]; e < j->obs_start[i + 1]; e++) {
                const uam_insn *d = &blk->insn[j->obs_list[e]];
                const uam_ref refs[2] = { d->a, d->guard };
                for (unsigned k = 0; k < 2; k++)
                    if (!uam_ref_is_none(refs[k]) && !uam_ref_is_imm(refs[k]) && cold_temp(j, refs[k])
                        && !clo_add(j, j->def_of[refs[k]], tag, &nc))
                        return false;
            }
            for (uint32_t w = first; w < nc; w++) {   /* nc grows: the transitive closure */
                const uam_insn *c = &blk->insn[j->clo_list[w]];
                const uam_ref refs[3] = { c->a, c->b, c->c };
                for (unsigned k = 0; k < 3; k++)
                    if (!uam_ref_is_none(refs[k]) && !uam_ref_is_imm(refs[k]) && cold_temp(j, refs[k])
                        && !clo_add(j, j->def_of[refs[k]], tag, &nc))
                        return false;
            }
            for (uint32_t a = first + 1; a < nc; a++) {   /* program order (insertion sort) */
                const uint32_t v = j->clo_list[a];
                uint32_t b = a;
                for (; b > first && j->clo_list[b - 1] > v; b--)
                    j->clo_list[b] = j->clo_list[b - 1];
                j->clo_list[b] = v;
            }
            if (nc - first > CLO_MAX) {
                for (uint32_t w = first; w < nc; w++)
                    j->forced[j->clo_list[w]] = 1;
                over = true;
            }
        }
        j->clo_start[n] = nc;
        if (!over)
            return true;
    }
}

bool jit_defer_analyze(uam_jit *j, const uam_block *blk)
{
    const uint32_t n = blk->n_insn;
    if (n + 1 > j->cap_ins) {
        const uint32_t cap = n + 1;
        uint8_t *ok = realloc(j->okind, cap);
        if (ok) j->okind = ok;
        uint8_t *df = realloc(j->dfr, cap);
        if (df) j->dfr = df;
        uint32_t *os = realloc(j->obs_start, sizeof(uint32_t) * cap);
        if (os) j->obs_start = os;
        uint32_t *pe = realloc(j->pend, sizeof(uint32_t) * cap);
        if (pe) j->pend = pe;
        uint8_t *pl = realloc(j->pend_live, cap);
        if (pl) j->pend_live = pl;
        uint8_t *co = realloc(j->cold, cap);
        if (co) j->cold = co;
        uint8_t *fo = realloc(j->forced, cap);
        if (fo) j->forced = fo;
        uint32_t *cs = realloc(j->clo_start, sizeof(uint32_t) * cap);
        if (cs) j->clo_start = cs;
        uint32_t *st = realloc(j->stamp, sizeof(uint32_t) * cap);
        if (st) j->stamp = st;
        if (!ok || !df || !os || !pe || !pl || !co || !fo || !cs || !st)
            return false;
        j->cap_ins = cap;
    }
    const uint32_t nt = blk->n_temp;
    if (nt + 1 > j->cap_tmp) {
        const uint32_t cap = nt + 1;
        uint32_t *de = realloc(j->def_of, sizeof(uint32_t) * cap);
        if (de) j->def_of = de;
        uint32_t *ba = realloc(j->bad, sizeof(uint32_t) * cap);
        if (ba) j->bad = ba;
        uint32_t *nr = realloc(j->nread, sizeof(uint32_t) * cap);
        if (nr) j->nread = nr;
        if (!de || !ba || !nr)
            return false;
        j->cap_tmp = cap;
    }
    memset(j->dfr, 0, n);
    memset(j->cold, 0, n);
    memset(j->forced, 0, n);
    memset(j->obs_start, 0, sizeof(uint32_t) * (n + 1));
    memset(j->clo_start, 0, sizeof(uint32_t) * (n + 1));
    for (uint32_t t = 0; t < nt; t++)
        j->def_of[t] = NO_TEMP;
    for (uint32_t i = 0; i < n; i++)
        if (!uam_ref_is_none(blk->insn[i].dst) && !uam_ref_is_imm(blk->insn[i].dst))
            j->def_of[blk->insn[i].dst] = i;
    if (!j->defer)
        return true;

    /* classify, and size the byte map */
    bool first = true;
    uint32_t nb = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uam_insn *in = &blk->insn[i];
        j->okind[i] = obs_kind(blk, in, &first);
        if ((j->okind[i] == OK_PUT || j->okind[i] == OK_GET) && in->aux + in->width / 8u > nb)
            nb = in->aux + in->width / 8u;
        if (j->okind[i] == OK_VOP)
            for (unsigned s = 0; s < 4; s++)
                if (uam_vop_slot(in, s) + UAM_VOP_SLOT_BYTES > nb)
                    nb = uam_vop_slot(in, s) + UAM_VOP_SLOT_BYTES;
    }
    if (!jit_grow(j, &j->kbytes, &j->cap_kb, nb + 1, 1))
        return false;

    /* backward: kbytes = the bytes a later unguarded PUT overwrites before any read */
    memset(j->kbytes, 0, nb);
    for (uint32_t i = n; i-- > 0;) {
        const uam_insn *in = &blk->insn[i];
        const unsigned len = in->width / 8u;
        switch (j->okind[i]) {
        case OK_PUT: {
            bool all = true;
            for (unsigned b = 0; b < len; b++)
                all = all && j->kbytes[in->aux + b];
            j->dfr[i] = all;
            if (!jit_guard_temp(in))
                memset(j->kbytes + in->aux, 1, len);
            break;
        }
        case OK_GET:
            memset(j->kbytes + in->aux, 0, len);
            break;
        case OK_VOP:
            memset(j->kbytes + uam_vop_slot(in, 0), 1, UAM_VOP_SLOT_BYTES);
            for (unsigned s = 1; s <= uam_vopinfo_table[uam_vop_kind(in)].n_src; s++)
                memset(j->kbytes + uam_vop_slot(in, s), 0, UAM_VOP_SLOT_BYTES);
            break;
        case OK_HARD:
            memset(j->kbytes, 0, nb);
            break;
        default:
            break;
        }
    }

    /* forward: the pending writes at each soft point. A write still pending where a PUT
     * done in place overlaps it would undo that PUT when replayed later: it is done in
     * place too (un-deferred), and the pass starts over until nothing changes. */
    for (;;) {
        bool changed = false;
        uint32_t np = 0, no = 0;
        for (uint32_t i = 0; i <= n; i++) {
            j->obs_start[i] = no;
            const uint8_t k = i < n ? j->okind[i] : OK_HARD;   /* the block's end */
            const uam_insn *in = i < n ? &blk->insn[i] : NULL;
            if (k == OK_PUT || k == OK_VOP) {
                const uint32_t off = k == OK_VOP ? uam_vop_slot(in, 0) : in->aux;
                const unsigned len = k == OK_VOP ? UAM_VOP_SLOT_BYTES : in->width / 8u;
                const bool g = jit_guard_temp(in);
                uint32_t keep = 0;
                for (uint32_t p = 0; p < np; p++) {
                    const uam_insn *d = &blk->insn[j->pend[p]];
                    const uint8_t m = cover(d->aux, d->width / 8u, off, len);
                    if (m && j->dfr[i]) {
                        if (!g)
                            j->pend_live[p] &= (uint8_t)~m;   /* replayed after: it wins */
                    } else if (m) {
                        if (g || (j->pend_live[p] & (uint8_t)~m)) {
                            j->dfr[j->pend[p]] = 0;          /* the overlap rule */
                            changed = true;
                        }
                        j->pend_live[p] = 0;
                    }
                    if (j->pend_live[p]) {
                        j->pend[keep] = j->pend[p];
                        j->pend_live[keep++] = j->pend_live[p];
                    }
                }
                np = keep;
                if (j->dfr[i]) {
                    j->pend[np] = i;
                    j->pend_live[np++] = (uint8_t)((1u << len) - 1);
                }
            } else if (k == OK_SOFT && np) {
                if (!jit_grow(j, &j->obs_list, &j->cap_obs, no + np, sizeof(uint32_t)))
                    return false;
                memcpy(j->obs_list + no, j->pend, sizeof(uint32_t) * np);
                no += np;
            } else if (k == OK_HARD) {
                for (uint32_t p = 0; p < np; p++) {   /* none by construction; to be safe */
                    j->dfr[j->pend[p]] = 0;
                    changed = true;
                }
                np = 0;
            }
        }
        if (!changed)
            break;
    }
    return cold_analyze(j, blk);
}

/* ---- the code arena ------------------------------------------------------------ */

static void *arena_map(size_t size)
{
#if defined(__APPLE__)
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#else
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    return m == MAP_FAILED ? NULL : m;
}

/* Let this thread write the arena (on), or execute it again (off). */
static void arena_write(bool on)
{
#if defined(__APPLE__)
    pthread_jit_write_protect_np(!on);
#else
    (void)on;
#endif
}

/* Code was just written to [p, p + n): make instruction fetch see it. */
static void arena_sync(void *p, size_t n)
{
    __builtin___clear_cache((char *)p, (char *)p + n);
}

/* ---- public interface -------------------------------------------------- */

uam_jit *uam_jit_create(uam_exec *x)
{
    /* UAM_JIT_ARENA=bytes sizes the code arena (at least ARENA_MIN): a small one is
     * recycled often, to test that. */
    size_t size = ARENA_SIZE;
    const char *as = getenv("UAM_JIT_ARENA");
    if (as && *as) {
        const unsigned long long v = strtoull(as, NULL, 0);
        size = v < ARENA_MIN ? ARENA_MIN : v < ARENA_SIZE ? (size_t)v : ARENA_SIZE;
    }
    void *mem = arena_map(size);
    if (!mem)
        return NULL;
    uam_jit *j = calloc(1, sizeof(*j));
    if (!j) {
        munmap(mem, size);
        return NULL;
    }
    j->x = x;
    j->arena = mem;
    j->arena_size = size;
    /* Host features and registers. UAM_JIT_BASELINE=1 turns optional features off (to
     * test the fallbacks). */
    if (!jit_host_init(j)) {
        munmap(mem, size);
        free(j);
        return NULL;
    }
    size_t stub_off[UAM_DTLB_SETS][16];
    jit_host_stubs(j, stub_off);
    arena_write(true);
    memcpy(mem, j->cb, j->n);
    arena_write(false);
    arena_sync(mem, j->n);
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        for (unsigned v = 0; v < 16; v++)
            j->jc.cstub[s][v] = (uint8_t *)mem + stub_off[s][v];
    for (unsigned t = 0; t < UAM_JIT_FTHUNKS; t++)
        j->jc.fthunk[t] = j->fthunk_off[t] ? (uint8_t *)mem + j->fthunk_off[t] : NULL;
    j->arena_base = j->arena_used = (j->n + 15) & ~(size_t)15;
    j->jc.cpu = x->cpu;
    j->jc.regfile = x->cpu->regfile;
    j->jc.helpers = &x->cpu->isa->helpers;
    j->jc.helper_calls = x->cpu->hart ? x->cpu->hart->helper_calls : NULL;
    j->jc.sched = x->sched;
    j->jc.stats = &x->stats;
    /* UAM_JIT_REGS=N allocates temps to only N registers (0: none), to test spilling. */
    const char *nr = getenv("UAM_JIT_REGS");
    j->n_pool = j->pool_max;
    if (nr && *nr && strtoul(nr, NULL, 0) < j->pool_max)
        j->n_pool = (unsigned)strtoul(nr, NULL, 0);
    /* UAM_JIT_NODEFER=1 does every register write in place (no deferral to cold paths). */
    const char *nd = getenv("UAM_JIT_NODEFER");
    j->defer = !(nd && *nd && strcmp(nd, "0") != 0);
    /* UAM_JIT_JTAB_BITS=N uses only 2^N jump table entries (1..12), to test collisions. */
    const char *jb = getenv("UAM_JIT_JTAB_BITS");
    j->jtab_bits = JTAB_BITS;
    if (jb && *jb && strtoul(jb, NULL, 0) >= 1 && strtoul(jb, NULL, 0) < JTAB_BITS)
        j->jtab_bits = (unsigned)strtoul(jb, NULL, 0);
    for (unsigned k = 0; k < (1u << JTAB_BITS); k++)
        j->jc.jtab[k].epoch = LINK_NONE;
    /* Profiling output. Every JIT of the process appends to the same files. */
    const char *pm = getenv("UAM_PERF_MAP");
    if (pm && *pm && strcmp(pm, "0") != 0) {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/perf-%d.map", (int)getpid());
        j->perf_map = fopen(path, "a");
        if (j->perf_map)
            fprintf(j->perf_map, "%llx %zx uam:code-store-stubs\n",
                    (unsigned long long)(uintptr_t)j->arena, j->arena_base);
    }
    const char *om = getenv("UAM_JIT_OPMAP");
    if (om && *om)
        j->opmap = fopen(om, "a");
    const char *co = getenv("UAM_JIT_CODE");
    if (co && *co)
        j->code_out = fopen(co, "a");
    return j;
}

/* --jit-code: the block just compiled, as placed (before jit.c writes the link slots'
 * sites, which are host addresses): a header with what keys it (hart, ISA, guest pc,
 * privilege level, code key) and its size, then its bytes in hex, 32 to a line, every
 * instruction that places a host address written as {the name of what it addresses},
 * then the code offsets of the constant EXITs' jumps (the slots' sites). Nothing in it
 * depends on where the arena or the library was mapped. */
static void write_code(uam_jit *j, const uam_block *blk, bool recycled)
{
    FILE *f = j->code_out;
    const uam_cpu *cpu = j->x->cpu;
    if (recycled)
        fputs("arena recycled\n", f);
    fprintf(f, "block cpu%u %s pc=0x%llx priv=%u key=0x%llx bytes=%zu\n", cpu->index,
            cpu->isa->name, (unsigned long long)blk->guest_pc, cpu->priv,
            (unsigned long long)cpu->code_key, j->n);
    unsigned col = 0;
    uint32_t r = 0;
    for (size_t i = 0; i < j->n;) {
        fputs(col ? " " : "  ", f);
        while (r < j->n_relocs && (j->relocs[r].pos < i || !j->relocs[r].len))
            r++;   /* none overlap; an empty one names nothing */
        if (r < j->n_relocs && j->relocs[r].pos == i) {
            fprintf(f, "{%s}", j->relocs[r].name);
            col += (unsigned)j->relocs[r].len;
            i += j->relocs[r].len;
            r++;
        } else {
            fprintf(f, "%02x", j->cb[i]);
            col++;
            i++;
        }
        if (col >= 32) {
            fputc('\n', f);
            col = 0;
        }
    }
    if (col)
        fputc('\n', f);
    if (j->n_slots) {
        fprintf(f, "  slots at 0x%zx:", j->slots_off);
        for (unsigned k = 0; k < j->n_slots; k++) {
            if (j->slot_pc[k] == LINK_NONE)
                fputs(" -", f);
            else
                fprintf(f, " 0x%zx", j->slot_site[k]);
        }
        fputc('\n', f);
    }
    fflush(f);
}

/* Describe the block just placed at `code` in the perf map and the op map. */
static void write_profile_maps(uam_jit *j, const uam_block *blk, const uint8_t *code)
{
    const char *isa = j->x->cpu->isa->name;
    if (j->perf_map) {
        fprintf(j->perf_map, "%llx %zx uam:%s:0x%llx\n", (unsigned long long)(uintptr_t)code,
                j->n, isa, (unsigned long long)blk->guest_pc);
        fflush(j->perf_map);
    }
    if (!j->opmap)
        return;
    fprintf(j->opmap, "B %llx %zx %llx %s\n", (unsigned long long)(uintptr_t)code, j->n,
            (unsigned long long)blk->guest_pc, isa);
    for (uint32_t k = 0; k < j->n_marks; k++) {
        const jit_opmark *m = &j->marks[k];
        fprintf(j->opmap, "M %x %s %u", m->off, mark_name[m->kind], m->idx);
        if (m->kind == MK_OP || m->kind == MK_SLOW) {
            const uam_insn *in = &blk->insn[m->idx];
            fprintf(j->opmap, " %s.%u", uam_opinfo_table[in->op].mnemonic, in->width);
            if (in->op == UAM_OP_GET || in->op == UAM_OP_PUT)
                fprintf(j->opmap, "@%u", in->aux);
            if (in->op == UAM_OP_IMARK)
                fprintf(j->opmap, " 0x%llx", (unsigned long long)blk->imm[uam_ref_index(in->a)]);
        }
        fputc('\n', j->opmap);
    }
    fflush(j->opmap);
}

void uam_jit_set_helper_calls(uam_jit *j, uint64_t *counts)
{
    j->jc.helper_calls = counts;
}

unsigned uam_jit_fnative(const uam_jit *j) { return j ? j->fnative : 0; }
void     uam_jit_fp_count(uam_jit *j) { j->fnative |= UAM_JIT_FN_COUNT; j->jc.fp_counting = 1; }
uint64_t uam_jit_fp_cold(const uam_jit *j) { return j ? j->jc.fp_cold : 0; }

unsigned uam_jit_vlevel(const uam_jit *j) { return j ? j->v.level : 0; }
void uam_jit_vops(const uam_jit *j, unsigned long *native, unsigned long *called)
{
    *native = j ? j->v.n_native : 0;
    *called = j ? j->v.n_called : 0;
}

#if defined(__x86_64__)   /* the code generator with native V ops */
void jit_vop_after(uam_jit *j, const uam_insn *in)
{
    switch ((uam_opcode)in->op) {
    case UAM_OP_PUT:
        jit_vop_put(j, in->aux, in->width);
        return;
    case UAM_OP_VOP:                                      /* saw to it itself */
    case UAM_OP_LD:                                       /* its bridge path refills */
    case UAM_OP_IMARK: case UAM_OP_COST: case UAM_OP_GET: case UAM_OP_FENCE: case UAM_OP_FENV:
    case UAM_OP_EXIT:                                     /* a taken one does not come back */
        return;
    case UAM_OP_ST:
        if (!(in->flags & UAM_ACC_X))                     /* as LD; a conditional one is a call */
            return;
        break;
    default:
        if (!(uam_opinfo_table[in->op].props & (UAM_P_EFFECT | UAM_P_GUARD))
            && jit_host_pure_inline(j, (uam_opcode)in->op))
            return;
        break;
    }
    jit_vop_forget(j);   /* its code may call C, or use the vector registers itself */
}
#endif

void uam_jit_destroy(uam_jit *j)
{
    if (!j)
        return;
    munmap(j->arena, j->arena_size);
    if (j->perf_map)
        fclose(j->perf_map);
    if (j->opmap)
        fclose(j->opmap);
    if (j->code_out)
        fclose(j->code_out);
    free(j->relocs);
    free(j->marks);
    free(j->sites);
    free(j->site_refs);
    free(j->stubs);
    free(j->frel);
    free(j->okind);
    free(j->dfr);
    free(j->obs_start);
    free(j->obs_list);
    free(j->pend);
    free(j->pend_live);
    free(j->kbytes);
    free(j->cold);
    free(j->forced);
    free(j->clo_start);
    free(j->clo_list);
    free(j->stamp);
    free(j->def_of);
    free(j->bad);
    free(j->nread);
    free(j->snaps);
    free(j->rd);
    free(j->reg_of);
    free(j->in_mem);
    free(j->last_use);
    free(j->use_start);
    free(j->use_cur);
    free(j->use_pos);
    free(j->linked);
    free(j->ends);
    free(j->starts);
    free(j);
}

/* The common start of every block's compilation: no slots, sites, stubs or marks yet,
 * the site at the block's first instruction. */
static void compile_reset(uam_jit *j, const uam_block *blk)
{
    j->n = 0;
    j->overflow = false;
    j->n_slots = j->n_slot_refs = 0;
    j->n_marks = 0;
    j->n_relocs = 0;
    j->n_sites = j->n_site_refs = j->n_stubs = j->n_snaps = j->n_frel = 0;
    j->flag_temp = UAM_REF_NONE;
    j->cur = (jit_site){ blk->guest_pc, blk->guest_pc, 0 };
    j->cur_emitted = false;
}

bool uam_jit_compile(uam_jit *j, uam_block *blk)
{
    compile_reset(j, blk);
    /* The form, per translation: a hart on a cycle clock gets the cycle form (REDESIGN
     * 19.7; it runs through uam_jit_run_cycles), any other today's code. */
    const uam_clock *clk = j->x ? j->x->cpu->clock : NULL;   /* NULL: a bare executor */
    j->cyc = clk && uam_clock_is_cycle(clk);
    j->cp = j->ck = j->cfold = j->cst = j->boff = 0;
    j->bus = j->cyc && j->x->b.bus;
    j->dset = -1;   /* jit_dset */
    if (!jit_host_compile(j, blk) || j->overflow) {
        blk->backend = UAM_JIT_INTERP;
        if (j->code_out) {
            fprintf(j->code_out, "block cpu%u %s pc=0x%llx priv=%u key=0x%llx interpreted\n",
                    j->x->cpu->index, j->x->cpu->isa->name, (unsigned long long)blk->guest_pc,
                    j->x->cpu->priv, (unsigned long long)j->x->cpu->code_key);
            fflush(j->code_out);
        }
        return true;
    }
    if (j->n > j->arena_size - j->arena_base)
        return false;   /* a single block larger than the arena: impossible in practice */
    const bool recycle = j->arena_used + j->n > j->arena_size;
    if (recycle) {
        /* Arena full: drop every compiled block (and every link), then restart this one. */
        uam_tcache_flush(&j->x->tc);
        j->x->stats.jit_arena_flushes++;
        j->arena_used = j->arena_base;   /* the shared stubs stay */
        j->arena_gen++;
        j->n_linked = j->n_ends = 0;     /* the linked jumps are gone with their code */
        j->n_starts = 0;
        if (j->opmap)
            fputs("R\n", j->opmap);   /* the addresses below are reused from here on */
    }
    if (j->code_out)
        write_code(j, blk, recycle);
    uint8_t *code = j->arena + j->arena_used;
    /* a constant EXIT's slot records where its jump instruction is */
    for (unsigned k = 0; k < j->n_slots; k++) {
        if (j->slot_pc[k] == LINK_NONE)
            continue;
        const uint64_t site = (uint64_t)(uintptr_t)code + j->slot_site[k];
        memcpy(&j->cb[j->slots_off + sizeof(jit_slot) * k + offsetof(jit_slot, entry)], &site, 8);
    }
    for (unsigned k = 0; k < j->n_frel; k++) {   /* the direct calls to the F routines */
        const int32_t rel = (int32_t)((const uint8_t *)j->jc.fthunk[j->frel[k].t]
                                      - (code + j->frel[k].pos + 4));
        memcpy(&j->cb[j->frel[k].pos], &rel, 4);
    }
    arena_write(true);
    memcpy(code, j->cb, j->n);
    arena_write(false);
    arena_sync(code, j->n);
    j->x->stats.code_bytes += j->n;
    write_profile_maps(j, blk, code);
    j->arena_used += (j->n + 15) & ~(size_t)15;   /* keep 16-byte alignment */
    if (j->x->cpu->dtlb_scope
        && jit_grow(j, &j->starts, &j->cap_starts, j->n_starts + 1, sizeof(*j->starts)))
        j->starts[j->n_starts++] = (struct jit_start){ code, blk };
    blk->backend = code;
    blk->backend_free = NULL;                      /* bulk-freed with the arena */
    return true;
}

#define JIT_IC_FAR (UINT64_C(1) << 62)

/* Point the jump of a constant EXIT (slot s) at `target`, or unlink it (NULL). The jump
 * must be in the code placed since the arena was last recycled, and be such a jump:
 * anything else would be a JIT bug that writes into code it does not own, silently, so
 * it stops the process instead. */
UAM_HOT("30_jit")
static void link_direct(const uam_jit *j, const jit_slot *s, const uint8_t *target)
{
    uint8_t *site = (uint8_t *)(uintptr_t)s->entry;
    if (site < j->arena + j->arena_base || site + 4 > j->arena + j->arena_used
        || !jit_host_link_site(site)) {
        fprintf(stderr, "uam: jit: link at %p is not a jump of the arena's current code\n",
                (void *)site);
        abort();
    }
    arena_write(true);
    jit_host_link(site, target);
    arena_write(false);
    arena_sync(site, 4);
}

/* A kept hart: the translation-cache entry of the block whose code holds `at` (a slot or
 * a jump of the current arena), or NULL. Only while that block lives. */
static const struct uam_tc_entry *entry_holding(const uam_jit *j, const void *at)
{
    const uint8_t *p = at;
    uint32_t lo = 0, hi = j->n_starts;   /* the last start at or below p */
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (j->starts[mid].code <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo ? uam_tcache_entry_of(&j->x->tc, j->starts[lo - 1].blk) : NULL;
}

/* A kept hart's link about to be made (linked[n_linked], from the pending slot to blk):
 * its ends (none known for the links before it that have none). The slot's block lives
 * while pend_tc holds. */
static void link_ends(uam_jit *j, const uam_block *blk)
{
    uam_exec *x = j->x;
    if (!jit_grow(j, &j->ends, &j->cap_ends, j->n_linked + 1, sizeof(struct jit_link_ends)))
        return;   /* this link has none (n_ends stays) */
    while (j->n_ends < j->n_linked)
        j->ends[j->n_ends++] = (struct jit_link_ends){ NULL, NULL };
    const struct uam_tc_entry *to = uam_tcache_entry_of(&x->tc, blk);
    j->ends[j->n_ends++] = (struct jit_link_ends){
        to && x->tc.gen == j->pend_tc ? entry_holding(j, j->pend_slot) : NULL, to };
}

/* The link epoch's value for (priv, code) in the current base epoch: the one it was
 * given, else a new one (the oldest key's triple taken when all are in use). */
static uint64_t key_epoch(uam_jit *j, unsigned priv, uint64_t code)
{
    for (unsigned k = 0; k < j->n_keyval; k++)
        if (j->keyval[k].priv == priv && j->keyval[k].code == code)
            return j->keyval[k].value;
    unsigned k = j->n_keyval < JIT_KEYS ? j->n_keyval++ : j->keyval_next;
    if (j->n_keyval == JIT_KEYS)
        j->keyval_next = (k + 1) % JIT_KEYS;
    j->keyval[k] = (struct jit_keyval){ priv, code, ++j->epoch_last };
    return j->epoch_last;
}

UAM_HOT("30_jit")
void uam_jit_run(uam_jit *j, const uam_block *blk, uint64_t *temps, uam_jit_chain *chain,
                 uam_block_result *res)
{
    uam_jit_ctx *jc = &j->jc;
    uam_exec *x = j->x;
    uam_cpu *cpu = x->cpu;

    /* Each data-TLB set holds translations made in one privilege class: translation
     * permissions depend on it (a user-mode access to a kernel page must fault). The
     * block was compiled for the set of the level it runs at (the tcache keeps it to
     * that level). */
    if (!jc->dtlb_ok || cpu->priv != jc->dtlb_priv)
        dtlb_enter(j);
    /* Links belong to an epoch: the base epoch, and within it the value of the current
     * privilege level and code key (key_epoch). A linked block may have become invalid
     * when the base epoch moves (a block freed or replaced, a translation changed): then
     * every link dies, but on a kept hart the direct links between kept blocks after a
     * change of translation alone (below). Those native code compares (computed EXITs, the jump table) die
     * with the value; the direct jumps of constant EXITs are unlinked here, one by one.
     * Native code runs between two such points with the links it had at the first or
     * made since, exactly as it does with slots compared against jc->epoch.
     * A change of key alone keeps every link. A block is found under its own key only
     * (the translation cache), native code chains only while the key is unchanged (a
     * bridge that changes the level stops the chain, a code-key change requests an exit,
     * and a stopped chain records no link), and a pending link is made only under the
     * key its block missed under (below): so a direct link joins two blocks of one key
     * and stays right until the base epoch moves. The jump table is shared by every
     * block and matches the target pc alone; its entries, and the computed EXITs'
     * slots, carry the value of the key they were made under, and code running under
     * another key compares another value and misses. */
    if (!j->key_valid || x->tc.gen != j->key_tc || cpu->xlate_gen != j->key_xgen
        || cpu->priv != j->key_priv || cpu->code_key != j->key_code) {
        x->stats.jit_epochs++;
        if (!j->key_valid || x->tc.gen != j->key_tc || cpu->xlate_gen != j->key_xgen) {
            if (j->key_valid) {
                if (cpu->xlate_gen != j->key_xgen)
                    x->stats.jit_epochs_xlate++;
                else
                    x->stats.jit_epochs_tc++;
            }
            /* A kept hart whose translations alone changed (no block freed or
             * stale): a link stays if the blocks at both its ends are still found where
             * their code was fetched from with no new translation (uam_tcache_kept). The
             * lookup would return its target now, the one block of that pc, key and
             * pages; and its own block is that of its pc for the same reason. */
            const bool keep = cpu->dtlb_scope && j->key_valid && x->tc.gen == j->key_tc;
            uint64_t unlinked = 0;
            uint32_t n = 0;
            for (uint32_t k = 0; k < j->n_linked; k++)
                if (j->linked[k].gen == j->arena_gen) {   /* else gone with its code */
                    if (keep && k < j->n_ends && j->ends[k].from && j->ends[k].to
                        && uam_tcache_kept(&x->tc, j->ends[k].from)
                        && uam_tcache_kept(&x->tc, j->ends[k].to)) {
                        j->linked[n] = j->linked[k];
                        j->ends[n++] = j->ends[k];
                        continue;
                    }
                    link_direct(j, j->linked[k].slot, NULL);
                    unlinked++;
                }
            x->stats.jit_unlinks += unlinked;
            j->n_linked = j->n_ends = n;
            j->n_keyval = j->keyval_next = 0;
            j->key_valid = true;
            j->key_tc = x->tc.gen;
            j->key_xgen = cpu->xlate_gen;
        } else {
            x->stats.jit_epochs_key++;
        }
        j->key_priv = cpu->priv;
        j->key_code = cpu->code_key;
        jc->epoch = key_epoch(j, cpu->priv, cpu->code_key);
    }
    /* The last native block's EXIT missed its link and led here: link it. The run loop
     * just validated blk for the current epoch and has nothing to do before entering it
     * that it would not also check at the EXIT (no hook on blk: chain->link). The slot
     * may be in the arena (a block's own) or in jc (the jump table). */
    if (j->pend_slot) {
        if (chain->link && j->pend_arena == j->arena_gen && blk->guest_pc == j->pend_pc
            && cpu->priv == j->pend_priv && cpu->code_key == j->pend_code) {
            const uint8_t *body = (const uint8_t *)blk->backend + j->body_off;
            if (j->pend_slot->epoch == LINK_DIRECT) {
                /* a constant EXIT that missed is unlinked: not in the list yet */
                if (jit_grow(j, &j->linked, &j->cap_linked, j->n_linked + 1,
                             sizeof(struct jit_linked))) {
                    if (cpu->dtlb_scope && x->tc.kept_any)
                        link_ends(j, blk);
                    j->linked[j->n_linked].slot = j->pend_slot;
                    j->linked[j->n_linked++].gen = j->arena_gen;
                    link_direct(j, j->pend_slot, body);
                    x->stats.jit_links++;
                }
            } else {
                x->stats.jit_slot_links++;
                arena_write(true);
                j->pend_slot->entry = (uint64_t)(uintptr_t)body;
                j->pend_slot->pc = blk->guest_pc;
                j->pend_slot->epoch = jc->epoch;
                arena_write(false);
            }
        }
        j->pend_slot = NULL;
    }

    jc->temps = temps;   /* the executor may grow it between runs */
    jc->chain_left = jc->chain_budget = chain->budget;
    jc->link_slot = NULL;
    jc->dgen = cpu->bus->direct_gen;
    jc->wgen = cpu->bus->write_gen;
    jc->priv = cpu->priv;
    jc->next_when = uam_sched_next(x->sched);
    /* Where native code stops at an IMARK: at once after an exit request, else at the
     * deadline, or sooner than a deadline too far for icount - icount_stop to be a
     * signed number (2^62 instructions on: never reached, and stopping there is
     * harmless). */
    uint64_t stop = cpu->exit_request ? 0 : cpu->icount_deadline;
    if (stop > cpu->icount && stop - cpu->icount > JIT_IC_FAR)
        stop = cpu->icount + JIT_IC_FAR;
    cpu->icount_stop = jc->ic_base = stop;
    ((void (*)(uam_jit_ctx *))blk->backend)(jc);
    *res = jc->res;
    chain->hops = jc->chain_budget - jc->chain_left;
    if (jc->link_slot && res->kind == UAM_BR_NEXT) {
        j->pend_slot = jc->link_slot;
        j->pend_pc = res->pc;
        j->pend_arena = j->arena_gen;
        j->pend_priv = j->key_priv;   /* the key at entry: chaining never changes it */
        j->pend_code = j->key_code;
        j->pend_tc = x->tc.gen;
    }
}

/* A cycle translation runs as any other, its stop register cycles - icount_stop. The clip
 * above, made against the instruction count, holds for it too: time ends at
 * UAM_SCHED_TIME_MAX (2^62 root ticks) and a cycle clock is no faster than the root, so
 * the hart's cycles stay below 2^62 past its epoch's count and stop - cycles is a signed
 * number; a deadline clipped JIT_IC_FAR instructions on stops at worst at the end of
 * time, before it, which is harmless as on the instruction clock. */
void uam_jit_run_cycles(uam_jit *j, const uam_block *blk, uint64_t *temps,
                        uam_jit_chain *chain, uam_block_result *res)
{
    uam_jit_run(j, blk, temps, chain, res);
    j->refill_cap = 0;   /* for this run only */
    /* a timeline that counts a shadow of the hart's cycles follows them now: native code
     * and its bridges leave it behind (sched.h, uam_cycle_node) */
    uam_cycle_moved(uam_cycle_of(j->x->cpu->clock));
}

void uam_jit_chain_refill(uam_jit *j, uint64_t limit, uint32_t cap)
{
    j->refill_limit = limit;
    j->refill_cap = cap;
}

#endif /* UAM_JIT_HOST */
