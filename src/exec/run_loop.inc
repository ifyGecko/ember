/*
 * run_loop.inc - The body of the run loop (run.c), included in run_loop: with `cyc`
 * false in run.c, for a hart on the instruction clock, and with `cyc` true
 * (UAM_RUN_CYCLES) in run_cycles.c, for a hart on a cycle clock (REDESIGN 19.6). Not a
 * header: the statements of a function whose parameters are
 *
 *     uam_exec *x, uint64_t limit, uint64_t tlimit, bool smp
 *
 * and in which `cyc` is a compile-time constant. The two forms differ only where time is
 * the hart's: the deadline is in its cycles, the instruction limit becomes a time bound
 * (and, where instructions may cost more than one cycle, a bound by whole blocks: run.c,
 * bound_by_blocks), a spin pass counts its cycles, and blocks run in the cycle form of
 * the JIT or of the interpreter. On a cycle clock the timeline follows the hart's time
 * (sched.h, uam_cycle_node): whenever it moved without the hart (an idle skip, a skip from
 * outside), the hart catches up first.
 */
    uam_cpu *cpu = x->cpu;
    const uam_isa *isa = cpu->isa;
    uam_run *c = x->run;
#if UAM_RUN_CYCLES
    uam_cycle_node *const cc = uam_cycle_of(cpu->clock);
    /* The instruction bound's anchor (below): cycles - icount where it was last set. */
    uint64_t slack = 0;
    bool anchored = false;
    x->hold = 0;   /* (limit_rule: set where the run stops short of its time limit) */
#endif
    for (;;) {
#if UAM_RUN_CYCLES
        uam_cycle_catch_up(x->sched, cc);
        /* a bus-timed hart that waits: its steals due by now cut to what is left of them
         * (none once over), wherever the wait is cut */
        if (__builtin_expect(x->bt.n_steal != 0, 0) && x->b.bus && cpu->waiting)
            (void)uam_bus_steal_woke(x, cpu->cycles);
#endif
        /* No block of this processor runs here: free what a flush retired. */
        if (x->tc.retired)
            uam_tcache_reap(&x->tc);
        /* Between blocks the origin (uam_origin) is the next instruction: what timers,
         * interrupts and hooks that run now act before. */
        cpu->insn_pc = cpu->pc;
        if (x->fault_stop)   /* asked for between blocks (a hook, a device's timer) */
            return fault_stopped(x, NULL);
        if (x->n_calls && called(x))
            return UAM_STOP_HOOK;
        if (uam_run_stop_asked(c))
            return UAM_STOP_REQUEST;
        if (c->smp_resync)   /* a snapshot restored mid-slice */
            return STOP_RESYNC;

        /* 0. Reset requested (by a device, between instructions). (A hart on a cost table
         * whose machine declares stalls holds one whose entry would not fit before the time
         * limit, the run stopping short of it, as at an interrupt below: run.c.) */
        if (c->reset_request) {
#if UAM_RUN_CYCLES
            if (__builtin_expect(x->bt.reset != 0, 0)
                && boundary_held(x, x->bt.reset, smp ? time_limit(c) : tlimit))
                return UAM_STOP_TIME_LIMIT;
#endif
            if (!do_reset(c, x))
                return UAM_STOP_RESET;
            continue;
        }
        if (cpu->icount >= limit)
            return smp ? STOP_SLICE : UAM_STOP_INSN_LIMIT;
#if UAM_RUN_CYCLES
        /* Several harts (run.c, rounds of time): `tlimit` is the round's end, and the turn
         * is over once the hart's own time reaches it or the next timer, which fires only
         * when every hart has reached it (the timeline may be ahead of this hart: another
         * hart has run past). The run's time limit is no barrier: it pauses the hart inside
         * its turn, which the next run goes on with (REDESIGN 19.9), once the hart would
         * start an instruction at or past it. The limit is tested first: one that falls on
         * a barrier pauses the hart there too, so the state at the pause is the same
         * whether or not a timer due at the limit was armed before the run. */
        if (smp) {
            const uint64_t next = uam_sched_next(x->sched), T = time_limit(c);
            const uint64_t b = next < tlimit ? next : tlimit;
            if (cpu->cycles >= uam_cycle_first(cc, T < b ? T : b))
                return T <= b ? UAM_STOP_TIME_LIMIT : STOP_SLICE;
        } else
#endif
        if (uam_sched_now(x->sched) >= tlimit)
            return UAM_STOP_TIME_LIMIT;

        /* 1. Time: fire due timers. Host input is polled periodically. A timer
         * that keeps re-arming itself in the past fills the firing budget:
         * go round again, so that stop requests (signals) are still seen. (Several harts on
         * cycle clocks: between turns, run.c.) First the passive timers of the ticks
         * complete here (clock.h): before anything of now. */
#if UAM_RUN_CYCLES
        if (!smp)
#endif
        {
            uam_sched_run_passive_before(x->sched, uam_sched_now(x->sched));
#if UAM_RUN_CYCLES
            /* a bus-timed hart that samples early notes each timer's deadline (bus_timing.c) */
            const unsigned fired = __builtin_expect(x->bt.sample != 0, 0) ? uam_bus_run_due(x)
                                 : uam_sched_run_due(x->sched);
#else
            const unsigned fired = uam_sched_run_due(x->sched);
#endif
            if (fired) {
                if (cpu->waiting)
                    stall_fired(c, fired);
                if (fired == UAM_SCHED_MAX_FIRE
                    && uam_sched_next(x->sched) <= uam_sched_now(x->sched)) {
                    /* No host input is delivered in here: a storm is stuck either way. */
                    c->stall = stall_rounds(c) + 1;
                    if (stalled(c))
                        return UAM_STOP_LIVELOCK;
                    continue;
                }
                /* A timer asked for a stop: seen here, at its tick, before the hart runs,
                 * waits or skips a spin's passes. A reset it requested is taken at this
                 * boundary (0), not after the next block, whose end depends on where the
                 * run was cut; and so is a fault stop (uam_machine_stop_at_fault). */
                if (uam_run_stop_asked(c))
                    return UAM_STOP_REQUEST;
                if (c->reset_request || x->fault_stop)
                    continue;
            }
        }
        if (c->host.poll && ++c->blocks_since_poll >= c->host.poll_interval) {
            c->blocks_since_poll = 0;
            c->host.poll(c->host.ctx);
            if (uam_run_stop_asked(c))   /* a host event asked for a stop: seen at its tick */
                return UAM_STOP_REQUEST;
            if (c->reset_request)   /* and a reset, as a timer's above */
                continue;
        }
        cpu->exit_request = false;
#if UAM_RUN_CYCLES
        /* 1b. Steals due (bus_timing.c): taken here, before the interrupts, unless they would
         * carry the hart past the time limit (held short of it, as an instruction is); the
         * loop comes round so that the timers due in them fire first. */
        if (__builtin_expect(x->bt.n_steal != 0, 0)) {
            const int st = uam_bus_steal_boundary(x, smp ? time_limit(c) : tlimit);
            if (st < 0)
                return UAM_STOP_TIME_LIMIT;
            if (st > 0)
                continue;
        }
        /* where a hart that waits wakes, if it does: here, before the entry's accesses */
        const bool was_waiting = cpu->waiting;
        const uint64_t woke = cpu->cycles;
#endif

        /* 2. Interrupts: only ever taken between blocks. (A bus-timed hart whose model
         * samples its lines before an instruction's end holds a line that rose past its
         * sample point for one more instruction; a hart on a cost table whose machine
         * declares stalls holds an interrupt whose entry would not fit before the time
         * limit, the run stopping short of it, as at a steal above: bus_timing.c.) */
        const uint64_t from_pc = cpu->pc;
#if UAM_RUN_CYCLES
        int ib;
        if (__builtin_expect(x->bt.boundary != 0, 0)
            && (ib = uam_bus_irq_boundary(x, smp ? time_limit(c) : tlimit)) != 0) {
            if (ib < 0)
                return UAM_STOP_TIME_LIMIT;
            /* held: not asked, an exit requested */
        } else
#endif
        if (isa->irq_take(cpu)) {
#if UAM_RUN_CYCLES
            /* (before the hooks: one may stop the run behind the entry) */
            if (__builtin_expect(x->bt.n_steal != 0, 0) && was_waiting)
                (void)uam_bus_steal_woke(x, woke);
#endif
            if (!irq_taken(x, from_pc))
                return UAM_STOP_IRQ_HOOK;
        }

        /* 3. Idle: skip virtual time to the next event (or wait for the host). */
        if (cpu->waiting) {
            if (isa->irq_wakeup(cpu)) {
                cpu->waiting = false;
            } else {
                if (smp)
                    return STOP_IDLE;
#if UAM_RUN_CYCLES
                /* A bus-timed hart's steals due inside the instruction that began the wait
                 * (armed by a timer fired at its end): taken before it, as inside any
                 * instruction (bus_timing.c); those due later go by while it waits (above,
                 * where its time catches up). */
                if (__builtin_expect(x->bt.n_steal != 0, 0) && x->b.bus
                    && x->bt.steal[0].at < cpu->cycles) {
                    const uint8_t n = x->bt.n_steal;
                    uam_bus_steal_inside(x);
                    if (x->bt.n_steal != n)
                        continue;
                }
#endif
                uam_stop_reason why = idle(c, tlimit, false);
                if (why != UAM_STOP_NONE)
                    return why;
                continue;
            }
        }
#if UAM_RUN_CYCLES
        /* woken (here or by the interrupt taken): its steals due by the wake, as much as was
         * left of them there, taken at this boundary. One that fell due in the stalls of the
         * entry just made, whether the hart ran or waited before it, is whole (every other due
         * was taken in 1b): on a hart without bus timing taken at the boundary behind the
         * entry, this one, so that a run cut here has it at the same place; on a bus-timed
         * hart in the instruction that follows (6). */
        if (__builtin_expect(x->bt.n_steal != 0, 0)
            && ((was_waiting && uam_bus_steal_woke(x, woke))
                || (!x->b.bus && x->bt.n_steal && x->bt.steal[0].at <= cpu->cycles)))
            continue;
#endif

        /* 4. PC hooks, once per arrival at a hooked pc. */
        if (x->n_hooks && uam_exec_has_pc_hook(x, cpu->pc)
            && !(x->hook_fired && x->hook_fired_pc == cpu->pc
                 && x->hook_fired_icount == cpu->icount)) {
            uint64_t pc = cpu->pc;
            uint32_t restores = cpu->restores;
            bool stop = run_hooks(x);
            uam_cpu_regs_written(cpu);   /* a hook's register writes: the keys (cpu.h) */
            /* A hook that moved the pc (not by restoring a snapshot, which brings the
             * state that goes with its pc): an instruction group split at this hook
             * does not continue (isa->pc_moved). */
            if (cpu->pc != pc && cpu->restores == restores && isa->pc_moved)
                isa->pc_moved(cpu);
            if (stop)
                return UAM_STOP_HOOK;
            /* A hook that emulated the function it hooks and returned for it. */
            if (cpu->pc != pc && cpu->frames)
                uam_frame_hook_return(cpu->frames, cpu->pc);
            if (cpu->pc != pc || uam_run_stop_asked(c) || c->reset_request || c->smp_resync
                || x->fault_stop)
                continue;
        }

        /* Keep the JIT data-TLB coherent with the bus: any mapping, code-page or
         * ROMD change bumps bus->direct_gen. Here, after everything above that may make
         * one (a timer that switches a region, the host poll, a hook), and before native
         * code runs. (A translation change drops what it must
         * itself: uam_cpu_xlate_changed all of it, uam_cpu_xlate_changed_page a page.) */
        if (x->jit && cpu->bus->direct_gen != x->seen_dgen) {
            uam_cpu_dtlb_flush(cpu);
            x->seen_dgen = cpu->bus->direct_gen;
            x->seen_wgen = cpu->bus->write_gen;
        } else if (x->jit && cpu->bus->write_gen != x->seen_wgen) {
            /* Direct write access was withdrawn (dirty tracking starts over: a snapshot
             * taken or restored); what is mapped where did not change, loads keep theirs. */
            uam_cpu_dtlb_flush_writes(cpu);
            x->seen_wgen = cpu->bus->write_gen;
        }

        /* 5. Find or translate the block. */
        int8_t *spin = NULL;   /* the block's spin state (spin.h), if it is cached */
        uam_block *blk = uam_tcache_find(&x->tc, cpu->pc, cpu->priv, cpu->xlate_gen, &spin);
        if (!blk) {
            uam_stop_reason why = UAM_STOP_NONE;
#if UAM_RUN_CYCLES
            blk = translate_missing(x, &why, smp ? time_limit(c) : tlimit);
#else
            blk = translate_missing(x, &why);
#endif
            if (!blk) {
                if (why != UAM_STOP_NONE)
                    return why;
                continue;
            }
#if UAM_RUN_CYCLES
            /* the most instructions a block of this hart has (the bound by blocks, 7) */
            if (blk->n_guest > x->max_guest)
                x->max_guest = blk->n_guest;
            /* and its longest instruction, where it has a cost table (limit_rule), with what
             * an exception's entry and an interrupt's can add */
            if (x->b.costs) {
                const uint64_t w = block_worst(blk, &x->bt, cpu);
                if (w > x->max_cost)
                    x->max_cost = w;
            }
#endif
        }

        /* 6. Deadline: stop the block when the next timer comes due, or at
         * the time limit (now < tlimit <= UAM_SCHED_TIME_MAX: no overflow), or where the
         * tick of the next passive timer is complete (clock.h; not in rounds, run.c). */
        uint64_t next = uam_sched_next(x->sched), now = uam_sched_now(x->sched);
#if !UAM_RUN_CYCLES
        if (__builtin_expect(x->sched->passive != NULL, 0)) {
            const uint64_t pe = uam_sched_passive_end(x->sched);
            next = pe < next ? pe : next;
        }
#endif
        uint64_t deadline = next == UINT64_MAX ? UINT64_MAX
                          : next <= now        ? cpu->icount
                                               : cpu->icount + (next - now);
        if (deadline - cpu->icount > tlimit - now)
            deadline = cpu->icount + (tlimit - now);
        cpu->icount_deadline = deadline < limit ? deadline : limit;
#if UAM_RUN_CYCLES
        bool tail = false;   /* limit_rule: blk alone, its groups that fit before the limit */
        {
            /* The cycle form: in the hart's cycles, the first at whose tick the timer is due
             * (the time limit reached); now is tick(at), so both are past at. The
             * instruction limit is a time bound: every instruction costs at least one
             * cycle, so a deadline `left` cycles away lets at most `left` instructions
             * start (limit > icount here: left >= 1).
             * The bound is anchored: limit + (cycles - icount) as they stood when it was
             * set, which stays safe while cycles - icount does not fall (every instruction
             * adds at least as much to cycles as to icount): `room` cycles away, at most
             * `room` <= `left` instructions start. It is set again when the hart reaches it
             * (room 0) or it would not be safe (a restore), not each time the loop comes
             * round (a timer, a host poll, a chain's end), so that where a block stops for
             * it depends on what the hart ran since, not on when the loop came round. Where
             * it binds and costs may exceed one, 7 trades it for the bound by whole blocks
             * once 6b (which counts spin passes against it) is past. */
            const uint64_t at = cpu->cycles, left = limit - cpu->icount, d = at - cpu->icount;
            if (!anchored || d < slack || d - slack >= left) {
                slack = d;
                anchored = true;
            }
            const uint64_t room = left - (d - slack);
            if (smp) {   /* the turn's barrier or the run's pause, in the hart's own time */
                const uint64_t T = time_limit(c), b = next < tlimit ? next : tlimit;
                deadline = uam_cycle_first(cc, T < b ? T : b);
                if (deadline <= at)   /* reached since the check above (a hook's timer) */
                    continue;
            } else {
                const uint64_t end = uam_cycle_first(cc, tlimit);
                if (__builtin_expect(x->sched->passive != NULL, 0)) {
                    const uint64_t pe = uam_sched_passive_end(x->sched);
                    next = pe < next ? pe : next;
                }
                deadline = next == UINT64_MAX ? UINT64_MAX : next <= now ? at
                                                           : uam_cycle_first(cc, next);
                if (deadline > end)
                    deadline = end;
            }
            /* a steal armed: blocks stop at the first boundary at or past its cycle, and a
             * bus-timed hart's accesses from it on look (bus_timing.c). One due by now fell
             * due in the stalls of the interrupt's entry just made (2, on a bus-timed hart):
             * the next instruction's accesses look, and the block stops behind it. */
            if (__builtin_expect(x->bt.n_steal != 0, 0)) {
                const uint64_t s = x->bt.steal[0].at > at ? x->bt.steal[0].at : at;
                if (s < deadline)
                    deadline = s;
            }
            /* A hart on a cost table: no instruction ends past the run's time limit (with
             * several harts the run's, not the round's end, run.c), limit_rule; held short
             * of it, the run stops there (several harts: a pause inside the turn). */
            if (x->b.costs) {
                const uint64_t T = smp ? time_limit(c) : tlimit;
                if (T < UAM_SCHED_TIME_MAX) {
                    const uint64_t lim = limit_rule(x, cc, blk, T, &tail);
                    if (lim == LIMIT_HELD)
                        return UAM_STOP_TIME_LIMIT;
                    if (lim < deadline)
                        deadline = lim;
                }
            }
            cpu->icount_deadline = deadline - at > room ? at + room : deadline;
        }
#endif

        /* 6b. A spin loop whose next pass would change nothing but icount (spin.h):
         * account for every whole pass before the deadline and the next host poll at
         * once, as the passes and the rounds of this loop between them would have,
         * then go round again. Not while blocks are traced or the pc is hooked.
         * TODO: a trace that detects device polling loops of any shape; the removed
         * --trace polls hung off this check (see the TODO at the end of spin.c). */
        if (spin && *spin >= 0 && !(x->trace & UAM_TRACE_BLOCKS)
            && !(x->n_hooks && uam_exec_has_pc_hook(x, cpu->pc))
#if UAM_RUN_CYCLES
            && !x->bt.held   /* an interrupt held for one instruction: that one alone */
            && !x->bt.n_steal   /* a steal armed: its cycle is no pass's */
#endif
            ) {
            if (*spin == 0)
                *spin = uam_spin_candidate(blk) ? SPIN_CAND : -1;
#if !UAM_RUN_CYCLES
            uint64_t k = *spin > 0 && cpu->icount_deadline > cpu->icount
                       ? (cpu->icount_deadline - cpu->icount) / blk->n_guest : 0;
#else       /* the cycle form: at most this many passes start before the deadline (each
             * costs at least n_guest cycles); their cost is known once the pass is */
            uint64_t k = *spin > 0 && cpu->icount_deadline > cpu->cycles
                       ? (cpu->icount_deadline - cpu->cycles) / blk->n_guest : 0;
#endif
            uint64_t room = UINT64_MAX;
            if (c->host.poll) {   /* no poll in between */
                room = c->blocks_since_poll < c->host.poll_interval
                     ? c->host.poll_interval - c->blocks_since_poll : 0;
                k = k < room ? k : room;
            }
            bool never = false;
            if (k && uam_spin_fixed(cpu, blk, x->temps, &never)
#if UAM_RUN_CYCLES
                /* the passes that start before the deadline, at the pass's own cost */
                && (k = spin_passes(cpu, blk, x->temps, room)) != 0
#endif
                ) {
                /* A stop asked since the loop's first look (a timer fired in 1, the host
                 * poll) is seen here, before the passes move the clock. */
                if (uam_run_stop_asked(c))
                    return UAM_STOP_REQUEST;
                *spin = SPIN_CAND;
                cpu->icount += k * blk->n_guest;
#if UAM_RUN_CYCLES
                cpu->cycles += k * uam_spin_pass_cost(blk, x->temps);
                uam_cycle_moved(cc);
#endif
                x->stats.blocks_executed += k;
                if (blk->backend && blk->backend != UAM_JIT_INTERP)
                    x->stats.blocks_native += k;
                if (c->host.poll)
                    c->blocks_since_poll += (uint32_t)(k - 1);
                continue;
            }
            if (k)   /* (the cycle form: a fixed pass with no room before the deadline too) */
                *spin = never || *spin - SPIN_CAND + 1 >= SPIN_GIVE_UP ? -1 : *spin + 1;
        }


        if (x->hist)
            hist_add(x, UAM_HIST_BLOCK, UAM_EXC_TRAP, blk->guest_pc, 0, 0);
        if (x->trace && trace_block(x, blk->guest_pc)) {
            flockfile(x->trace_out);   /* the line whole beside another thread's */
            fprintf(x->trace_out, "blk 0x%llx icount=%llu", (unsigned long long)blk->guest_pc,
                    (unsigned long long)cpu->icount);
            trace_cpu_end(x->trace_out, cpu);
            funlockfile(x->trace_out);
        }

        /* 7. Execute (native if compiled, else interpreted) and act on the result.
         * Native code may run on into further blocks without coming back here
         * (jit.h, chaining) while nothing would make this loop act differently:
         * up to the next host poll, and never while tracing blocks. */
        uam_block_result r;
#if UAM_RUN_CYCLES
        /* The instruction bound by whole blocks (bound_by_blocks) where it is what stops the
         * hart (6: icount_deadline below the timers' deadline) and instructions may cost more
         * than one cycle (at a cost of one the time bound stops exactly at the limit). */
        const uint32_t hops = tail ? 0 : x->b.costs && cpu->icount_deadline < deadline
                            ? bound_by_blocks(x, blk, limit - cpu->icount, deadline) : UINT32_MAX;
#endif
        if (blk->backend && blk->backend != UAM_JIT_INTERP
#if UAM_RUN_CYCLES
            /* a bus-timed hart with a steal armed: the interpreter's bus form, whose every
             * access looks (bus_timing.c) */
            && !(__builtin_expect(x->bt.n_steal != 0, 0) && x->b.bus)
#endif
            ) {
            uam_jit_chain ch = { .budget = 0, .link = false };
            if (x->chain && !(x->trace & UAM_TRACE_BLOCKS) && !x->hist) {
                ch.budget = !c->host.poll ? CHAIN_MAX
                          : c->blocks_since_poll < c->host.poll_interval
                              ? c->host.poll_interval - 1 - c->blocks_since_poll : 0;
                /* A spin loop's EXIT back to itself must come back here (6b). */
                ch.link = !(x->n_hooks && uam_exec_has_pc_hook(x, blk->guest_pc))
                          && !(spin && *spin > 0);
            }
#if UAM_RUN_CYCLES
            if (tail) {
                ch.budget = 0;   /* blk alone: its groups were found to fit, no other's */
            } else if (ch.budget > hops) {
                /* blk fits whole (bound_by_blocks gave hops): the chain's budget is refilled
                 * in native code by the same rule (jit.c, jit_br_refill) up to what it had */
                if (blk->n_guest <= limit - cpu->icount)
                    uam_jit_chain_refill(x->jit, limit, ch.budget - hops);
                ch.budget = hops;
            }
            uam_jit_run_cycles(x->jit, blk, x->temps, &ch, &r);
#else
            uam_jit_run(x->jit, blk, x->temps, &ch, &r);
#endif
            x->stats.blocks_native += 1 + ch.hops;
            x->stats.blocks_executed += ch.hops;
            x->stats.blocks_chained += ch.hops;
            if (c->host.poll)
                c->blocks_since_poll += ch.hops;
        }
        else if (cyc && __builtin_expect(!x->b.bus, 1))
            /* a block the JIT did not compile, in the interpreter's cycle form */
            r = uam_interp_block_cycles(cpu, blk, &isa->helpers, x->temps);
        else if (cyc)   /* the same on a bus-timed hart: its accesses at their offsets */
            r = uam_interp_block_bus(cpu, blk, &isa->helpers, x->temps);
        else
            r = uam_interp_block(cpu, blk, &isa->helpers, x->temps);
        x->stats.blocks_executed++;
#if UAM_RUN_CYCLES
        /* A bus-timed hart's steals due inside the instruction that ended, where its model
         * halts on cycles that are no access: taken there, so at its end, before anything
         * stops the run (bus_timing.c). */
        if (__builtin_expect(x->bt.n_steal != 0, 0) && x->b.bus)
            uam_bus_steal_inside(x);
#endif

        switch (r.kind) {
        case UAM_BR_INTERRUPTED:
            /* Block coverage: the block that resumes here is no new block. */
            if (cpu->cov && cpu->cov->contexts)
                uam_cov_skip_at(cpu->cov, r.pc);
            /* fall through */
        case UAM_BR_NEXT:
            cpu->pc = r.pc;
            if (x->fault_stop)
                return fault_stopped(x, NULL);
            break;
        case UAM_BR_WAIT:
            cpu->pc = r.pc;
            cpu->waiting = true;
            if (x->fault_stop)
                return fault_stopped(x, NULL);
            break;
        case UAM_BR_FAULT:
            if (__builtin_expect(x->call_left, 0)) {   /* a call answered (call.c): cpu->pc is set */
                x->call_left = false;
                break;
            }
            if (x->fault_stop)
                return fault_stopped(x, &r.exc);
            if (!deliver(x, &r.exc))
                return UAM_STOP_EXC_HOOK;
            break;
        case UAM_BR_TRAP:
            switch (r.trap_class) {
            case UAM_TRAP_EXCEPTION:
                if (x->fault_stop)
                    return fault_stopped(x, &r.exc);
                if (!deliver(x, &r.exc))
                    return UAM_STOP_EXC_HOOK;
                break;
            case UAM_TRAP_DEBUG:
                cpu->pc = r.pc;
                return UAM_STOP_DEBUG;
            case UAM_TRAP_HALT:
                cpu->pc = r.pc;
                c->stop_status = (int64_t)r.exc.cause;
                return UAM_STOP_HALT;
            }
            break;
        }
    }
