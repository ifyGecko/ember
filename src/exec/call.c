/*
 * call.c - A call offered to the instruments that answer calls (uam/calls.h; REDESIGN 26.3).
 *
 * `deliver` (run.c) comes here first for every synchronous exception of a hart with such an
 * instrument, or whose calls are traced. The ISA says whether the trap is a call, where the
 * hart goes on behind it and what else completing the instruction leaves (isa.h, call_of);
 * the handlers are asked in the order placed. A call instruction that raises no exception is
 * offered by its ISA's helper in front of it (uam_cpu_offer_call), which the lifter emits only
 * while someone listens: what listens changing, the hart's code is translated anew
 * (uam_exec_calls_changed). After an answer the hart stands where a pc hook
 * that moved the pc would leave it, and the run loop comes round to that boundary: a stop or
 * a reset the handler asked for, a timer it armed, a line it drove are all seen there.
 *
 * The time a handler charges is a steal of the hart's cycle at that boundary, so what holds
 * for steals holds for it: the timers due inside it fire before the interrupts of the
 * boundary are taken, and one that would end past the run's time limit is held, the run
 * stopping short of the limit (bus_timing.c, uam_bus_steal_boundary). That boundary knows the
 * charge itself, so the limit rule (run.c) has nothing to foresee.
 *
 * One copy for harts on either clock: nothing here is on the path of a block.
 */
#include <stdarg.h>
#include <stdio.h>

#include "uam/exec.h"
#include "uam/hot.h"
#include "uam/machine_core.h"
#include "uam/sched.h"
#include "uam/stepped.h"

const char *uam_call_class_name(uam_call_class c)
{
    return c == UAM_CALL_SYSTEM ? "system" : c == UAM_CALL_BREAK ? "break"
         : c == UAM_CALL_TRAP ? "trap" : "?";
}

void uam_exec_calls_changed(uam_exec *x)
{
    const bool on = x->call_subs.live || (x->trace & UAM_TRACE_CALL);
    if (on == x->call_on)
        return;
    x->call_on = on;
    if (x->cpu->isa->lifts_calls) {   /* its blocks hold the offers, or do not */
        uam_exec_flush(x);
        uam_cpu_request_exit(x->cpu);
    }
}

static __attribute__((noinline, cold)) void trace_call(const uam_exec *x, const uam_call *c,
                                                       const char *by, bool asked)
{
    FILE *out = x->trace_out;
    flockfile(out);   /* the line whole beside another thread's */
    fprintf(out, "call: %s number=%llu pc=0x%llx %s%s icount=%llu", uam_call_class_name(c->cls),
            (unsigned long long)c->number, (unsigned long long)c->pc,
            by ? "answered by " : asked ? "declined" : "not offered", by ? by : "",
            (unsigned long long)x->cpu->icount);
    if (x->cpu->index)
        fprintf(out, " hart=%s", uam_brick_name(uam_cpu_brick(x->cpu)));
    fputc('\n', out);
    funlockfile(out);
}

/* The handler broke its contract: the run stops at the call at pc, whose instruction restarts
 * at `restart` (as an observer's stop leaves it). */
static __attribute__((noinline, cold, format(printf, 5, 6)))
void broke(uam_exec *x, const char *name, uint64_t pc, uint64_t restart, const char *fmt, ...)
{
    char why[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    uam_log(UAM_LOG_ERROR, "machine", "calls %s: %s pc 0x%llx: %s", name,
            uam_brick_name(uam_cpu_brick(x->cpu)), (unsigned long long)pc, why);
    x->cpu->pc = restart;
    uam_exec_request_stop_at_fault(x, NULL, UAM_STOP_ERROR);
}

/* What a handler broke by its answer, if it did (a restore first: nothing it left is the
 * call's then). */
static __attribute__((noinline, cold)) void answer_broke(uam_exec *x, uint64_t pc, uint64_t restart,
                                                         const char *name, const uam_call *c,
                                                         uint32_t restores, uint32_t max)
{
    if (x->cpu->restores != restores)
        broke(x, name, pc, restart, "the handler restored a snapshot");
    else if (c->next == UAM_CALL_NO_NEXT)
        broke(x, name, pc, restart, "a call in a delay slot was answered without saying where to go on");
    else
        broke(x, name, pc, restart, "the handler charged %u cycles, max_cycles is %u",
              (unsigned)c->cycles, (unsigned)max);
}

/* The instrument's name, by its entry: gone if the handler took its own instrument off. */
static const char *name_at(const uam_subs *s, uint32_t i)
{
    return s->v[i].id >= 0 ? ((const uam_calls *)s->v[i].ctx)->base.brick.name : "(removed)";
}

/* exc: the exception that may be a call; NULL: a call of class cls and `number` at pc, `next`
 * behind it, offered in front of its instruction. one: the hart has one instrument and its calls
 * are not traced, the common case, compiled apart: nothing to loop over, and nothing to keep for
 * a second handler or a line (26.9's bar notices each). The entries are read in place and again after a handler, which may have moved
 * the list. The list's depth says that a handler runs (uam_run_in_call). */
static inline __attribute__((always_inline)) bool offer(uam_exec *x, const uam_exception *exc,
                                                        unsigned cls, uint64_t number, uint64_t at,
                                                        uint64_t next, bool one)
{
    uam_cpu *cpu = x->cpu;
    const uam_isa *isa = cpu->isa;
    uam_call c = { .cls = (uam_call_class)cls, .number = number, .pc = at, .next = next,
                   .next_known = !exc };
    uint64_t rest = 0;
    if (exc && (exc->kind != UAM_EXC_TRAP || !isa->call_of || !isa->call_of(cpu, exc, &c, &rest)))
        return false;
#define RESTART (exc && (exc->flags & UAM_EXC_F_CONT) ? exc->parent_pc : at)
    const uam_call of = one ? (uam_call){ .cls = c.cls, .next = c.next } : c;

    const uint64_t pc = cpu->pc, insn_pc = cpu->insn_pc;
    const uint32_t restores = cpu->restores;
    cpu->pc = cpu->insn_pc = at;   /* what the handler asks for and does is the call's */
    bool asked = false, answered = false;
    uam_subs *s = &x->call_subs;
    const uint32_t all = uam_subs_begin(s), n = one ? 1 : all;
    uint32_t i = 0;
    for (; i < n; i++) {
        if (!one && s->v[i].id < 0)
            continue;
        uam_calls *k = s->v[i].ctx;
        if (!(k->cfg.classes & of.cls))
            continue;
        if (!one && asked)   /* the one before may have written into it */
            c = of;
        asked = true;
        const uint32_t max = k->cfg.max_cycles;
        answered = k->cfg.fn(k->cfg.ctx, cpu->hart, &c) == UAM_CALL_ANSWERED;
        if (__builtin_expect(cpu->restores != restores
                             || (answered && (c.next == UAM_CALL_NO_NEXT || c.cycles > max)), 0)) {
            answer_broke(x, at, RESTART, name_at(s, i), &c, restores, max);
            uam_subs_end(s);
            return true;
        }
        if (answered) {
            if (__builtin_expect(s->v[i].id >= 0, 1))
                k->answered++;
            break;
        }
    }
    if (!one && (x->trace & UAM_TRACE_CALL) && cpu->icount >= x->trace_after)
        trace_call(x, &of, answered ? name_at(s, i) : NULL, asked);
    if (!answered) {
        uam_subs_end(s);
        cpu->pc = pc;
        cpu->insn_pc = insn_pc;
        return false;
    }
    if (isa->regs_written)
        isa->regs_written(cpu);   /* the handler's writes: as uam_cpu_regs_written (cpu.h) */
    cpu->pc = c.next;
    if (c.next == of.next) {
        if (exc && isa->call_answered)
            isa->call_answered(cpu, &c, rest);
    } else {   /* as after a pc hook that moved the pc (run_loop.inc, 4) */
        if (isa->pc_moved)
            isa->pc_moved(cpu);
        if (cpu->frames)
            uam_frame_hook_return(cpu->frames, cpu->pc);
    }
    /* Other software ran in between, as it would have at the vector: a reservation the hart
     * held is lost. */
    cpu->resv.valid = false;
    if (c.cycles && cpu->clock && uam_clock_is_cycle(cpu->clock) && !uam_bus_charge(x, c.cycles))
        broke(x, name_at(s, i), at, RESTART, "no room for the %u cycles it charged: the hart holds %u "
              "steals", (unsigned)c.cycles, UAM_HART_STEALS);
    uam_subs_end(s);
    return true;
#undef RESTART
}

static __attribute__((noinline)) bool offer_all(uam_exec *x, const uam_exception *exc,
                                                unsigned cls, uint64_t number, uint64_t at,
                                                uint64_t next)
{
    return offer(x, exc, cls, number, at, next, false);
}

UAM_HOT("95_call")
bool uam_exec_offer_call(uam_exec *x, const uam_exception *exc)
{
    return x->call_subs.n == 1 && !(x->trace & UAM_TRACE_CALL)
               ? offer(x, exc, 0, 0, exc->pc, UAM_CALL_NO_NEXT, true)
               : offer_all(x, exc, 0, 0, exc->pc, UAM_CALL_NO_NEXT);
}

UAM_HOT("95_call")
bool uam_cpu_offer_call(uam_cpu *cpu, unsigned cls, uint64_t number, uint64_t pc, uint64_t next,
                        uint32_t cycles)
{
    uam_exec *x = cpu->hart ? cpu->hart->exec : NULL;
    if (!x || !x->call_on)   /* the last listener gone since the block was translated */
        return false;
    if (__builtin_expect(x->b.bus, 0))
        uam_bus_reach_call(x, cycles);
    if (!(x->call_subs.n == 1 && !(x->trace & UAM_TRACE_CALL)
              ? offer(x, NULL, cls, number, pc, next, true)
              : offer_all(x, NULL, cls, number, pc, next)))
        return false;
    if (__builtin_expect(cpu->hart->stepped != NULL, 0))
        uam_stepped_answered(cpu->hart);
    x->call_left = true;   /* to the run loop, as behind a trapping call: a stop, a charge, a line */
    return true;
}
