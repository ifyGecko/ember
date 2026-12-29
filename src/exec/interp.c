/*
 * interp.c - Reference interpreter for UAM-IR.
 *
 * Executes one verified block. This file is a direct transcription of the
 * semantics in docs/uam-isa.md section 7; every edge case (division by zero,
 * over-wide shifts, guards) is handled here exactly as specified, and other
 * backends are validated against it.
 *
 * Temporaries are stored zero-extended to 64 bits and always masked to their
 * width, so operands can be read without re-masking.
 *
 * The block loop has two forms from this one source (REDESIGN 19.6), told apart by the
 * compile-time constant `cyc`: uam_interp_block for a hart on the instruction clock, built
 * here, and uam_interp_block_cycles for a hart on a cycle clock, built from this file by
 * interp_cycles.c (UAM_INTERP_CYCLES 1). Each in a translation unit of its own: the
 * instruction clock's form is compiled exactly as it was, the compiler deciding what to
 * inline into it with no other caller in view. A third, uam_interp_block_bus, is the cycle
 * form that makes an access at its offset (bus timing, ir.h), built by interp_bus.c
 * (UAM_INTERP_BUS 1) for a bus-timed hart alone, so the cycle form of every other hart is
 * compiled as it was.
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/bus.h"
#include "uam/exec.h"
#include "uam/fp_call.h"
#include "uam/machine_core.h"

#include "../ir/ir_eval.h"
#include "execops.h"
#include "vop.h"

/* Value of an operand at width w. */
static inline uint64_t opnd(const uam_block *blk, const uint64_t *t, uam_ref r, unsigned w)
{
    if (uam_ref_is_imm(r))
        return blk->imm[uam_ref_index(r)] & uam_mask(w);
    return t[r];
}

/* Pure operations: everything that only computes (semantics in src/ir/ir_eval.h). */
static uint64_t eval_pure(const uam_insn *in, uint64_t x, uint64_t y, uint64_t z, unsigned src_w)
{
    uint64_t r;
    if (uam_ir_eval_pure((uam_opcode)in->op, in->width, x, y, z, src_w, &r))
        return r;
    fprintf(stderr, "uam interp: opcode %u is not pure\n", in->op);
    abort();
}

/* An F op (docs/uam-isa.md section 7.8), insn i of the block: a call of the core's entry
 * point (uam/fp_call.h) with the hart's float context; its result. An FMA's environment is
 * the operand of the FENV right before it. Out of line: no ISA a default board runs emits
 * one. */
static __attribute__((noinline)) uint64_t exec_fop(uam_cpu *cpu, const uam_block *blk,
                                                   const uint64_t *t, uint32_t i)
{
    const uam_insn *in = &blk->insn[i];
    const uam_opcode op = (uam_opcode)in->op;
    const unsigned W = in->width;
    uint32_t env = 0;
    uint64_t b = 0, c = 0;
    if (op == UAM_OP_FMA) {
        env = (uint32_t)opnd(blk, t, blk->insn[i - 1].a, 32);
        c = opnd(blk, t, in->c, W);
    } else if (!uam_ref_is_none(in->c)) {
        env = (uint32_t)opnd(blk, t, in->c, 32);
    }
    const unsigned aw = op == UAM_OP_FFROMI ? ((in->aux & UAM_F_I64) ? 64 : 32) : W;
    const uint64_t a = opnd(blk, t, in->a, aw);
    if (!uam_ref_is_none(in->b))
        b = opnd(blk, t, in->b, op == UAM_OP_FTOI ? uam_fop_dst_width(op, W, in->aux) : W);
    return uam_fpj_entry(op, W, in->aux)(&cpu->fp, env, a, b, c, in->aux);
}

/* A V op (docs/uam-isa.md section 7.9): its function in vop.c, on the slots; its summary, if
 * it has one. */
static void exec_vop(uam_cpu *cpu, const uam_insn *in, uint64_t *t)
{
    uint8_t *rf = cpu->regfile;
    const uint32_t s = uam_vop_entry_of(in)->fn(rf + uam_vop_slot(in, 0), rf + uam_vop_slot(in, 1),
                                                rf + uam_vop_slot(in, 2), rf + uam_vop_slot(in, 3),
                                                uam_vop_imm(in));
    if (!uam_ref_is_none(in->dst))
        t[in->dst] = s;
}

/* An op of a profile, F or V. One case of the interpreter's switch and one call for both: a
 * second one cost guests that run neither 4 % at the loop's best place in the executable and
 * 19 % where the link left it (x86-64, GCC 14.2, the loop with its one jump: NEXT_OP; time
 * it before changing this or exec_fop). */
static __attribute__((noinline)) void exec_profile_op(uam_cpu *cpu, const uam_block *blk, uint64_t *t,
                                                      uint32_t i)
{
    const uam_insn *in = &blk->insn[i];
    if (in->op == UAM_OP_VOP)
        exec_vop(cpu, in, t);
    else
        t[in->dst] = exec_fop(cpu, blk, t, i);
}

/* Where the current guest instruction stands, for precise exception reports. */
typedef struct insn_pos {
    uint64_t pc;        /* the instruction being executed */
    uint64_t parent_pc; /* the instruction it continues (UAM_IMARK_CONT), else pc */
    bool     cont;
} insn_pos;

static uam_block_result fault(uam_exc_kind kind, const insn_pos *p, uint64_t tval, uint64_t cause)
{
    uam_block_result r = { .kind = UAM_BR_FAULT, .pc = p->pc };
    r.exc.kind = kind;
    r.exc.flags = p->cont ? UAM_EXC_F_CONT : 0;
    r.exc.pc = p->pc;
    r.exc.parent_pc = p->parent_pc;
    r.exc.cause = cause;
    r.exc.tval = tval;
    return r;
}

#define mem_fault_kind(st, store) uam_execops_fault_kind((st), (store))

#ifndef UAM_INTERP_CYCLES
#define UAM_INTERP_CYCLES 0
#endif
#ifndef UAM_INTERP_BUS
#define UAM_INTERP_BUS 0
#endif
#ifndef UAM_INTERP_STEPPED
#define UAM_INTERP_STEPPED 0
#endif
#if UAM_INTERP_CYCLES
#include "uam/hot.h"
#include "uam/sched.h"
#if UAM_INTERP_STEPPED
#define INTERP_BLOCK stepped_block_ir   /* stepped.c: the stepped interpreter's IR form */
#elif UAM_INTERP_BUS
#define INTERP_BLOCK uam_interp_block_bus
#else
#define INTERP_BLOCK uam_interp_block_cycles
#endif
/* The cycle form is the hot path of a hart on a cycle clock on the interpreter (hot.h): in
 * the group, last, its place there its own, not where the objects before it in the link
 * leave it (the cycle unit's run loop growing by a few bytes moved it, and four harts in
 * rounds on the interpreter by 2 %). */
#if UAM_INTERP_BUS
#define INTERP_HOT   /* a bus-timed hart's form: not in the group (it is the rare one) */
#else
#define INTERP_HOT UAM_HOT("90_interp_cycles")
#endif
/* The hart's cycles moved: a timeline that does not count them itself (a cycle clock whose
 * ratio is not 1, sched.h) moves with them, so that what the instruction asks of a device
 * sees its time. */
#define CYCLES_MOVED() do { if (cc) uam_cycle_moved(cc); } while (0)
#else
#define INTERP_BLOCK uam_interp_block
/* The function begins a 64-byte line and what a jump in it reaches begins half of one, so
 * where the link leaves it matters less (NEXT_OP below; only padding is added). GCC's
 * attribute: another compiler's loop was not timed and is laid out as it likes. */
#if defined(__GNUC__) && !defined(__clang__)
#define INTERP_HOT __attribute__((aligned(64), optimize("align-labels=32")))
#else
#define INTERP_HOT
#endif
#define CYCLES_MOVED() ((void)0)
#endif

#if UAM_INTERP_STEPPED
/* The stepped interpreter (stepped.c): each access at the cycle its table gives, the cycles
 * before it walked one by one (step_enter, step_leave: defined there). */
#define BUS_ENTER() const uint64_t bus_end = step_enter(cpu, addr, size, in->op == UAM_OP_ST, \
                                                        in->aux, cost)
#define BUS_LEAVE() step_leave(cpu, bus_end, in->op == UAM_OP_LD ? v : 0)
#define BUS_DUE(kind) ((void)0)
#elif UAM_INTERP_BUS
/* Bus timing (ir.h, "An access's offset"; interp_bus.c): an access is made at cycle aux - 1
 * of its instruction, whose static cost is `cost` and which stands at its end as known
 * (cycles: its start, the cost, the dynamic costs and stalls so far): bus_enter puts the
 * hart's time there and returns that end; bus_leave puts it at the end again, with any
 * stall the access returned. Inlined: the bus form is compiled apart (interp_bus.c), so
 * the other forms are what they were whatever it inlines; as two calls they cost a 6502's
 * bus-timed interpreter 9 % of its time (REDESIGN 23.19 T3). */
static inline __attribute__((always_inline)) uint64_t bus_enter(uam_cpu *cpu, uam_cycle_node *cc,
                                                                uint32_t cost, uint32_t aux)
{
    const uint64_t end = cpu->cycles;
    cpu->cycles = end - cost + (aux - 1);
    CYCLES_MOVED();
    return end;
}
static inline __attribute__((always_inline)) void bus_leave(uam_cpu *cpu, uam_cycle_node *cc,
                                                            uint32_t cost, uint32_t aux, uint64_t end)
{
    cpu->cycles = end + (cpu->cycles - (end - cost + (aux - 1)));
    CYCLES_MOVED();
}
#define BUS_ENTER() const uint64_t bus_end = __builtin_expect(in->aux != 0, 0)          \
                        ? bus_enter(cpu, cc, cost, in->aux) : 0
#define BUS_LEAVE() do { if (__builtin_expect(in->aux != 0, 0))                          \
                             bus_leave(cpu, cc, cost, in->aux, bus_end); } while (0)
/* Before every access, at its time: the timers due before a device access fire
 * (bus_timing.c), where that time is at or past the hart's deadline or an exit is asked. */
#define BUS_DUE(kind) do { if (__builtin_expect(cpu->cycles >= cpu->icount_deadline          \
                                                || cpu->exit_request, 0))                    \
                               uam_bus_due_at(cpu, addr, in->flags, size, (kind)); } while (0)
#else
#define BUS_ENTER() ((void)0)
#define BUS_LEAVE() ((void)0)
#define BUS_DUE(kind) ((void)0)
#endif

/* From one op to the next. In the instruction clock's form each of the ops nearly every
 * block is made of ends in a jump of its own to the next op's case, so the host predicts
 * that jump by the op it follows. One jump shared by all took a third of a guest's time,
 * and the same loop ran up to 28 % slower at one place in the executable than at another
 * (x86-64, GCC 14.2; tests/bench on the interpreter: time it, at several places, after a
 * change here). An op with a guard, the end of the block and every op that op_at names no
 * case for (one added later too) go through the loop's head and the switch, which alone say
 * what an op does. The other forms keep the one jump, their code as it was.
 *
 * What the head does for each op, and NEXT_OP too: the end test, the step, W and size. The
 * guard: NEXT_OP leaves an op that has one to the head, and without one the head does
 * nothing. Nothing else is done there: the stop test, the hart's pc, icount and cycles are
 * IMARK's case, coverage, compare and call records are ops, and an FMA finds the FENV
 * before it from its own place (OP_INDEX). What is added to the head belongs here too.
 * (A bare block, not do-while: its `break` leaves the switch.) */

/* The pure ops, in op_at and in the switch: there they are named beside `default`, so an op
 * of them given a case of its own as well is a duplicate case, which does not compile. */
#define PURE_OPS_FIRST UAM_OP_ADD
#define PURE_OPS_LAST  UAM_OP_SELECT

#if UAM_INTERP_CYCLES
#define OP_LABEL(name)
#define OP_INDEX() i
#define NEXT_OP() break
#else
#define OP_LABEL(name) name:
#define OP_INDEX() ((uint32_t)(in - blk->insn))
#define NEXT_OP()                                                      \
    {                                                                  \
        if (in + 1 == end || !uam_ref_is_none(in[1].guard))            \
            break;                                                     \
        in++;                                                          \
        W = in->width;                                                 \
        size = W / 8;                                                  \
        goto *op_at[in->op];                                           \
    }

/* op_at's ranges hold what they say, whatever is done to the opcode list (UAM_OPCODES,
 * ir.h): no opcode without an entry, and between PURE_OPS_FIRST and PURE_OPS_LAST the pure
 * ops, all of them and nothing else. An op added at the list's end needs no entry of its
 * own: op_at leaves it to the switch. */
_Static_assert(UAM_OP_IMARK == 0 && UAM_OP_GET == 1 && UAM_OP_PUT == 2 && UAM_OP_LD == 3
               && UAM_OP_ST == 4 && UAM_OP_AMO == 5 && UAM_OP_CAS == 6 && UAM_OP_FENCE == 7
               && PURE_OPS_FIRST == UAM_OP_FENCE + 1,
               "the opcodes before the pure ones changed: give each its entry in op_at (interp.c)");
_Static_assert(UAM_OP_EXIT == PURE_OPS_LAST + 1,
               "an opcode between the pure ones and EXIT: give it its entry in op_at (interp.c)");
_Static_assert(UAM_OP__COUNT <= 256, "op_at (interp.c) has an entry for each value of a byte");
#define UAM_X_PLACE(name, mn, nsrc, rk, props)                                              \
    _Static_assert(((props) == 0 && (nsrc) > 0)                                             \
                   == (UAM_OP_##name >= PURE_OPS_FIRST && UAM_OP_##name <= PURE_OPS_LAST),  \
                   "UAM_OP_" #name ": the pure ops are not PURE_OPS_FIRST to PURE_OPS_LAST" \
                   " any more: give it its entry in op_at and its case (interp.c)");
UAM_OPCODES(UAM_X_PLACE)
#undef UAM_X_PLACE
#endif

INTERP_HOT
uam_block_result INTERP_BLOCK(uam_cpu *cpu, const uam_block *blk,
                              const uam_helper_table *helpers, uint64_t *t)
{
    /* The form: true on a cycle clock, where the stop test reads cpu->cycles and every
     * instruction advances it by its cost (ir.h: its IMARK's, and a COST's). */
    const bool cyc = UAM_INTERP_CYCLES;
    const unsigned aw = blk->addr_width;
    insn_pos pos = { .pc = blk->guest_pc, .parent_pc = blk->guest_pc, .cont = false };
    uint32_t xf = 0;  /* translation fault sub-cause */
    bool first = true;
#if UAM_INTERP_CYCLES
    /* its clock, a cycle clock (NULL: none, a bare processor of a test) */
    uam_cycle_node *const cc = cpu->clock && uam_clock_is_cycle(cpu->clock)
                             ? uam_cycle_of(cpu->clock) : NULL;
#endif
#if UAM_INTERP_BUS
    uint32_t cost = 1;   /* the current instruction's static cost (an access's offset) */
#endif
#if UAM_INTERP_BUS && !UAM_INTERP_STEPPED
    /* a hart placed with the stepped interpreter (stepped.h): its blocks are its */
    if (__builtin_expect(cpu->hart->stepped != NULL, 0))
        return uam_interp_block_stepped(cpu, blk, helpers, t);
#endif

#if UAM_INTERP_CYCLES
    for (uint32_t i = 0; i < blk->n_insn; i++) {
        const uam_insn *in = &blk->insn[i];
#else
    /* NEXT_OP's case by opcode, all a byte can name */
    static const void *const op_at[256] = {
        [UAM_OP_IMARK] = &&op_imark,
        [UAM_OP_GET] = &&op_get,
        [UAM_OP_PUT] = &&op_put,
        [UAM_OP_LD] = &&op_ld,
        [UAM_OP_ST] = &&op_st,
        [UAM_OP_AMO ... UAM_OP_FENCE] = &&op_other,
        [PURE_OPS_FIRST ... PURE_OPS_LAST] = &&op_pure,
        [UAM_OP_EXIT ... 255] = &&op_other,
    };
    const uam_insn *const end = blk->insn + blk->n_insn;

    for (const uam_insn *in = blk->insn; in != end; in++) {
#endif
        unsigned W = in->width;
        unsigned size = W / 8;

        /* Guarded op with a false guard: no effect, dst = 0 (section 4.1). */
        if (!uam_ref_is_none(in->guard) && !opnd(blk, t, in->guard, 1)) {
            if (!uam_ref_is_none(in->dst))
                t[in->dst] = 0;
            continue;
        }

        OP_LABEL(op_other)
        switch ((uam_opcode)in->op) {
        case UAM_OP_IMARK: OP_LABEL(op_imark) {
            uint64_t pc = opnd(blk, t, in->a, aw);
            const bool cont = in->flags & UAM_IMARK_CONT;
            /* Asynchronous stop point (section 9). Never before the first
             * instruction (so every block makes progress) and never at a
             * continuation boundary such as a branch delay slot, which must
             * retire with the branch (UAM_IMARK_CONT). UAM_IMARK_BREAK ends
             * the block here for an executor hook. */
            if (!first && !cont
                && (UAM_INTERP_STEPPED   /* the stepped interpreter: one instruction a run */
                    || (in->flags & UAM_IMARK_BREAK) || cpu->exit_request
                    || (cyc ? cpu->cycles : cpu->icount) >= cpu->icount_deadline))
                return (uam_block_result){ .kind = UAM_BR_INTERRUPTED, .pc = pc };
            first = false;
            /* A continuation keeps the parent of the instruction it continues. */
            pos.parent_pc = cont ? pos.parent_pc : pc;
            pos.pc = pc;
            pos.cont = cont;
            cpu->insn_pc = pc;
            cpu->icount++;
#if UAM_INTERP_BUS
#if UAM_INTERP_STEPPED
            if (cont)
                step_cont(cpu);   /* a continuation: the instruction before it ended */
#endif
            /* its static cost: charged once its IMARK runs, as it may fault */
            cost = uam_imark_cost(in);
            cpu->cycles += cost;
            CYCLES_MOVED();
#if UAM_INTERP_STEPPED
            step_begin(cpu, pc, cost);
#endif
#else
            if (cyc) {   /* its static cost: charged once its IMARK runs, as it may fault */
                cpu->cycles += uam_imark_cost(in);
                CYCLES_MOVED();
            }
#endif
            NEXT_OP();
        }

#if UAM_INTERP_CYCLES
        case UAM_OP_COST:   /* a dynamic cost (ir.h), only on a hart that charges costs */
            cpu->cycles += opnd(blk, t, in->a, W);
            CYCLES_MOVED();
            break;
#endif

        case UAM_OP_GET: OP_LABEL(op_get)
            t[in->dst] = uam_cpu_reg_read(cpu, in->aux, W);
            NEXT_OP();
        case UAM_OP_PUT: OP_LABEL(op_put)
            uam_cpu_reg_write(cpu, in->aux, W, opnd(blk, t, in->a, W));
            NEXT_OP();

        case UAM_OP_LD: OP_LABEL(op_ld) {
            uint64_t addr = opnd(blk, t, in->a, aw), v = 0, fva;
            BUS_ENTER();   /* at its offset, on a bus-timed hart */
            BUS_DUE(UAM_XLATE_LOAD);
            uam_status st = uam_execops_load(cpu, addr, in->flags, size, &v, &xf, &fva);
            BUS_LEAVE();
            if (st != UAM_OK)
                return fault(mem_fault_kind(st, false), &pos, fva, xf);
            t[in->dst] = v;
            NEXT_OP();
        }
        case UAM_OP_ST: OP_LABEL(op_st) {
            uint64_t addr = opnd(blk, t, in->a, aw), fva;
            uint64_t v = opnd(blk, t, in->b, W);
            if (in->flags & UAM_ACC_X) {
                bool ok = false;
                uam_status st = uam_execops_store_x(cpu, addr, v, in->flags, size, &ok, &xf, &fva);
                if (st != UAM_OK)
                    return fault(mem_fault_kind(st, true), &pos, fva, xf);
                t[in->dst] = ok;
                break;
            }
            BUS_ENTER();
            BUS_DUE(UAM_XLATE_STORE);
            uam_status st = uam_execops_store(cpu, addr, v, in->flags, size, &xf, &fva);
            BUS_LEAVE();
            if (st != UAM_OK)
                return fault(mem_fault_kind(st, true), &pos, fva, xf);
            NEXT_OP();
        }
        case UAM_OP_AMO:
        case UAM_OP_CAS: {
            uint64_t addr = opnd(blk, t, in->a, aw), old = 0;
            const bool cas = in->op == UAM_OP_CAS;
            uam_status st = uam_execops_rmw(cpu, cas, cas ? UAM_AMO_XCHG : (uam_amo_op)in->aux, addr,
                                            opnd(blk, t, in->b, W),
                                            cas ? opnd(blk, t, in->c, W) : 0, in->flags, W, &old, &xf);
            if (st != UAM_OK)
                return fault(mem_fault_kind(st, true), &pos, addr, xf);
            t[in->dst] = old;
            break;
        }
        case UAM_OP_FENCE:
            /* A single interpreted hart is sequentially consistent, so
             * ordering fences are no-ops. FENCE.INSN needs no work either:
             * the bus invalidates translations on any write to a code page,
             * and the verifier guarantees the block ends right here. */
            break;

        case UAM_OP_EXIT:
            return (uam_block_result){ .kind = UAM_BR_NEXT, .pc = opnd(blk, t, in->a, aw) };

        case UAM_OP_SYSRD: {
            uint64_t v = 0;
            uam_status st = cpu->isa->sysreg_read(cpu, in->aux, &v);
            uam_cpu_observe_sysreg(cpu, in->aux, false, v & uam_mask(W), st);
            if (st != UAM_OK)
                return fault(UAM_EXC_SYSREG, &pos, in->aux, 0);
            t[in->dst] = v & uam_mask(W);
            break;
        }
        case UAM_OP_SYSWR: {
            const uint64_t v = opnd(blk, t, in->a, W);
            uam_status st = cpu->isa->sysreg_write(cpu, in->aux, v);
            uam_cpu_observe_sysreg(cpu, in->aux, true, v, st);
            if (st != UAM_OK)
                return fault(UAM_EXC_SYSREG, &pos, in->aux, 0);
            break;
        }

        case UAM_OP_TRAP: {
            uam_block_result r = { .kind = UAM_BR_TRAP, .pc = pos.pc,
                                   .trap_class = (uam_trap_class)in->aux };
            r.exc.kind = UAM_EXC_TRAP;
            r.exc.flags = pos.cont ? UAM_EXC_F_CONT : 0;
            r.exc.pc = pos.pc;
            r.exc.parent_pc = pos.parent_pc;
            r.exc.cause = opnd(blk, t, in->a, aw);
            r.exc.tval = opnd(blk, t, in->b, aw);
            return r;
        }
        case UAM_OP_WAIT:
            return (uam_block_result){ .kind = UAM_BR_WAIT, .pc = opnd(blk, t, in->a, aw) };

        case UAM_OP_HELPER: {
            const uam_helper_desc *hd = &helpers->desc[in->aux];
            uint64_t args[3] = { 0, 0, 0 };
            const uam_ref refs[3] = { in->a, in->b, in->c };
            for (unsigned k = 0; k < hd->n_args; k++)
                args[k] = opnd(blk, t, refs[k], hd->arg_width[k]);
            if (cpu->hart && cpu->hart->helper_calls)   /* uam_machine_count_helpers */
                cpu->hart->helper_calls[in->aux]++;
            uam_status st = UAM_OK;
            uint64_t v = hd->fn(cpu, args[0], args[1], args[2], &st);
            if (st != UAM_OK)
                return fault(UAM_EXC_HELPER, &pos, in->aux, 0);
            if (!uam_ref_is_none(in->dst))
                t[in->dst] = v & uam_mask(hd->result_width);
            break;
        }

        case UAM_OP_COV: {
            /* Edge counter (section 7.5); no effect on guest state or icount. */
            uam_cov_state *cs = cpu->cov;
            if (!cs)
                break;
            if (in->flags & UAM_COV_SPLIT)
                uam_cov_skip_at(cs, blk->imm[uam_ref_index(in->a)]);
            else if (in->flags & UAM_COV_ERET)
                uam_cov_eret(cs);
            else if (cs->pending)
                uam_cov_count_slow(cs, pos.pc, (uint32_t)blk->imm[uam_ref_index(in->a)],
                                   (uint32_t)blk->imm[uam_ref_index(in->b)]);
            else
                uam_cov_count(cs, pos.pc, (uint32_t)blk->imm[uam_ref_index(in->a)],
                              (uint32_t)blk->imm[uam_ref_index(in->b)]);
            break;
        }

        case UAM_OP_CMPLOG:
            /* Compare record (section 7.6); no effect on guest state or icount. */
            if (cpu->cmp)
                uam_cmp_note(cpu->cmp, in->aux, W | (unsigned)in->flags << 8,
                             opnd(blk, t, in->a, W), opnd(blk, t, in->b, W));
            break;

        case UAM_OP_FRAME: {
            /* Call tracking (section 7.7); no effect on guest state or icount. */
            uam_frame_state *fs = cpu->frames;
            if (!fs || !opnd(blk, t, in->b, 1))
                break;
            if (in->flags & UAM_FRAME_CALL)
                uam_frame_call(fs, opnd(blk, t, in->a, W), opnd(blk, t, in->c, W));
            else if (in->flags & UAM_FRAME_RET)
                uam_frame_ret(fs, opnd(blk, t, in->a, W), opnd(blk, t, in->c, W));
            else
                uam_frame_eret(fs);
            break;
        }

        case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
        case UAM_OP_FSQRT: case UAM_OP_FMA: case UAM_OP_FCVT: case UAM_OP_FTOI:
        case UAM_OP_FFROMI: case UAM_OP_FCMP: case UAM_OP_FCLASS: case UAM_OP_VOP:
            exec_profile_op(cpu, blk, t, OP_INDEX());
            break;
        case UAM_OP_FENV:   /* its FMA, right after it, reads its operand */
            break;

        case PURE_OPS_FIRST ... PURE_OPS_LAST:
        default: OP_LABEL(op_pure) {
            /* Pure computation. */
            const uam_opinfo *oi = &uam_opinfo_table[in->op];
            unsigned src_w = W;
            if (in->op == UAM_OP_ZEXT || in->op == UAM_OP_SEXT || in->op == UAM_OP_TRUNC)
                src_w = blk->temp_width[in->a];
            uint64_t x = oi->n_src > 0 ? opnd(blk, t, in->a, in->op == UAM_OP_SELECT ? 1 : src_w) : 0;
            uint64_t y = oi->n_src > 1 ? opnd(blk, t, in->b, W) : 0;
            uint64_t z = oi->n_src > 2 ? opnd(blk, t, in->c, W) : 0;
            t[in->dst] = eval_pure(in, x, y, z, src_w);
            NEXT_OP();
        }
        }
    }

    /* A verified block always ends in a terminator. */
    fprintf(stderr, "uam interp: block 0x%llx fell off the end\n", (unsigned long long)blk->guest_pc);
    abort();
}
