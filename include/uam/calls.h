/*
 * uam/calls.h - Calls answered: host code that does the work of a guest's call instruction
 * and lets the hart go on behind it.
 *
 * A call is an instruction whose purpose is to enter other software: a system call, a
 * software interrupt, a breakpoint, a conditional trap whose condition held. An instrument of
 * type "calls" (instrument.h), on one hart or on every hart whose ISA has call instructions,
 * is asked before the hart takes the exception such an instruction raises, or, where it raises
 * none (x86's syscall, the 6502's brk, the Z80's rst), before the instruction does anything:
 *
 *     static uam_call_verdict serve(void *ctx, uam_hart *h, uam_call *c)
 *     {
 *         uint64_t n;
 *         uam_hart_reg_read(h, "a7", &n);
 *         if (n != MY_PUTC)
 *             return UAM_CALL_DECLINED;       // the guest's own vector, as ever
 *         ...
 *         uam_hart_reg_write(h, "a0", 0);
 *         return UAM_CALL_ANSWERED;           // the hart goes on at c->next
 *     }
 *     uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = serve, .ctx = &mine });
 *
 * Answered, it was no exception: nothing counts, observes, traces or records one, and the
 * call costs its own instruction (its count and its cycles) and what the handler charges.
 * Declined, the next instrument is asked, in the order placed, and after the last the hart
 * takes the exception, or runs the instruction, exactly as with no instrument. A hart without
 * one pays one test where it takes an exception and nothing elsewhere: an instruction that
 * raises none is offered by code its translation holds only while an instrument is there (or
 * calls are traced), and placing or removing one discards the hart's translations.
 *
 * What the instruction does to enter other software is not done when it was answered: nothing is
 * pushed, no mode or mask changes, syscall writes neither rcx nor r11, brk leaves the I flag (and
 * D on a 65C02), rst leaves the internal WZ. The Z80's R counts the instruction's fetches.
 *
 * What a handler may do: read and write the hart's registers and memory as a pc hook may,
 * drive devices and lines, arm timers, ask for a stop (uam_machine_stop, seen at the next
 * boundary, behind the call). It must not restore or take a snapshot, nor run the machine:
 * the instruction it is in is not over. A handler that declines has changed nothing: the
 * exception's observer may stop the run at the instruction, and the call is offered again
 * when the hart goes on.
 *
 * Time: the machine's clock stands behind the instruction, as for the devices the
 * instruction before it reached. On a cycle clock that is behind all its static cycles (brk 7,
 * rst 11, and 4 more for each prefix), answered or not. On a bus-timed hart the accesses that
 * would enter are not made (brk's pushes and its vector, rst's pushes), those cycles being no
 * access; a line the handler drives has changed at the instruction's end, so the hart sees it
 * one instruction later, as any change behind its sample point. What the handler itself reads and writes takes no time.
 *
 * Repeatability. The instrument is altering: snapshots and recorded logs name it, and a
 * replay runs the handler again. So the handler must do the same every time: it sees time
 * only through the machine's clock and the world only through backends (backend.h), and
 * state it keeps from call to call is saved (`save` and `restore` below, with
 * uam_instrument_save_as, or a state part of the board's), the level of a line it drives
 * included (uam_state_put_signal). One that consults the host in
 * another way says so (`uses_host`): recording, replaying and fuzzing then refuse the
 * machine. What it keeps on the host it notes unrestorable (uam_machine_note_unrestorable).
 *
 * Threads: a handler runs on its machine's thread, so instruments of two machines must not
 * share a ctx: one per machine.
 *
 * Which instructions:
 *   RISC-V     ecall (SYSTEM); ebreak, c.ebreak (BREAK)
 *   MIPS       syscall (SYSTEM), break (BREAK), the trap instructions teq ... tnei (TRAP), in
 *              all three encodings; number: the code field
 *   PowerPC    sc (SYSTEM; number: its level on 64-bit); tw, twi, td, tdi (TRAP; number: the
 *              immediate twi and tdi compare with)
 *   ARM        svc (SYSTEM), bkpt (BREAK), ARM and Thumb; number: the immediate
 *   x86        int n (SYSTEM); int3, int1 (BREAK); into (TRAP); number: the vector. A gate's
 *              privilege is not looked at: no gate is used. syscall (SYSTEM), where
 *              EFER.SCE is on in 64-bit code; elsewhere it is #UD, as sysenter is everywhere
 *   AVR32      scall (SYSTEM); breakpoint (BREAK) unless debug events are masked
 *   Xtensa     syscall (SYSTEM); break, break.n (BREAK) below the debug level; number: the
 *              immediates s and t, s in the high four bits
 *   6502       brk (SYSTEM); number: the byte behind the opcode, 0 if nothing answers there; next:
 *              behind that byte
 *   Z80        rst (SYSTEM); number: its vector, 00h to 38h. An rst that a device puts on the bus
 *              in interrupt mode 0 is an interrupt and is not offered
 * An illegal instruction, a fault or an arithmetic exception is no call.
 *
 * Dependencies: instrument.h, hart.h.
 */
#ifndef UAM_CALLS_H
#define UAM_CALLS_H

#include "uam/hart.h"
#include "uam/instrument.h"
#include "uam/state.h"

typedef enum uam_call_class {
    UAM_CALL_SYSTEM = 1u << 0,   /* system calls and software interrupts */
    UAM_CALL_BREAK  = 1u << 1,   /* breakpoint instructions the hart delivers to its guest */
    UAM_CALL_TRAP   = 1u << 2,   /* conditional traps whose condition held */
} uam_call_class;

/* uam_call.next where the ISA cannot say it. */
#define UAM_CALL_NO_NEXT UINT64_MAX

typedef struct uam_call {
    uam_call_class cls;
    uint64_t number;       /* the instruction's immediate, vector or level; 0: it has none */
    uint64_t pc;           /* the instruction, as uam_hart_pc gives it (with its
                            * instruction-set bits) */
    uint64_t next;         /* where the hart goes on if answered; the handler may set it */
    bool     next_known;   /* false: the call is in a branch delay slot and the branch's target
                            * is gone; next is UAM_CALL_NO_NEXT, and to answer the handler must
                            * set it */
    uint32_t cycles;       /* 0; what the call takes beside its own instruction on a cycle
                            * clock, at most the config's max_cycles; the instruction clock
                            * counts instructions and ignores it */
} uam_call;

typedef enum uam_call_verdict { UAM_CALL_DECLINED, UAM_CALL_ANSWERED } uam_call_verdict;
typedef uam_call_verdict (*uam_call_fn)(void *ctx, uam_hart *h, uam_call *c);

typedef struct uam_calls_config {
    unsigned    classes;      /* the uam_call_class bits offered; 0: SYSTEM */
    uam_call_fn fn;
    void       *ctx;
    uint32_t    max_cycles;   /* the most one call may charge */
    bool        uses_host;    /* it consults the host outside backends: the instrument's type is
                               * "calls-host", nondeterministic */
    /* The handler's state in snapshots, both or neither: uam_instrument_save_as(i, "NAME")
     * then keeps it as the record "state/NAME" (state.h). */
    void      (*save)(void *ctx, uam_state_writer *w);
    void      (*restore)(void *ctx, uam_state_reader *r);
} uam_calls_config;

/*
 * Place an instrument `name` that answers calls on `target`: a hart, or NULL for every hart
 * of m whose ISA has call instructions. At any time; several on one hart are asked in the
 * order placed. *cfg is copied. NULL, with a "calls" error line: no handler, a class that does
 * not exist, one of save and restore alone, a target that is not a hart of m, a hart whose ISA
 * has no call instruction ("calls sys0: hart0 (avr): its ISA has no call instruction"), for
 * NULL no hart with one, a name taken, out of memory.
 *
 * The run stops with UAM_STOP_ERROR, a line, and the hart at the call when the handler
 * answered a call in a delay slot without setting next, charged more than max_cycles, or
 * restored a snapshot.
 */
uam_instrument *uam_calls_create(uam_machine *m, const char *name, uam_brick *target,
                                 const uam_calls_config *cfg);
/* How many calls it has answered since it was placed: a statistic, not state (a snapshot
 * restore leaves it). 0 for an instrument of another type. */
uint64_t        uam_calls_answered(const uam_instrument *i);
/* "system", "break" or "trap". */
const char     *uam_call_class_name(uam_call_class c);

#endif /* UAM_CALLS_H */
