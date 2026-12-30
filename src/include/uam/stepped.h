/*
 * uam/stepped.h - The stepped interpreter: a test executor that runs a bus-timed hart's
 * instructions as their bus cycles (REDESIGN 23.6). Core-private and test-only: no public
 * header declares it, uam-run offers no option for it, and every tool's uam_world_require
 * (the fuzz harness, the monitor, the gdb stub) refuses a world that holds a hart placed
 * with it.
 *
 * What it is. Placed on one bus-timed hart (uam_hart_set_bus_timing) before sealing, with
 * a bus-cycle table of the hart's ISA (uam_bus_table below): for each instruction, the list
 * of its bus cycles (cycle, kind, address), transcribed from the processor's documentation
 * independently of the lifter's schedule. The hart then runs on the interpreter alone (the
 * JIT is refused: uam_hart_set_jit returns false), one instruction a block run, in a form of
 * the interpreter of its own (stepped.c, outside the hot group). For each instruction it
 * asks the table for the instruction's cycles and walks them: at every cycle it brings the
 * hart's time there, fires the timers due by then (the noting loop, as bus timing's), and
 * calls `sync` on every device of the machine that has one; at a cycle that reads or
 * writes it makes the access the table names, checking that it is the IR's next access
 * (address and direction). Fetch cycles and internal cycles make no access (fetches are not
 * accesses, REDESIGN 23.3). At the instruction's end it checks the instruction's cycles
 * (what the IR charged) against the table's, and decides the interrupt poll at the table's
 * poll cycle. A steal (uam_hart_steal) is taken at the first cycle at or after its time
 * whose kind the model halts on (isa.h, steal_halts: a READ or WRITE cycle as such, a FETCH
 * or INTERNAL one as neither), its cycles walked one by one before that cycle (REDESIGN
 * 23.4); a stall an access returns moves the cycles after it; both move the poll's cycle
 * when taken at or before it.
 *
 * Two modes:
 *   UAM_STEPPED_REFERENCE  the table decides: an access the table names and the IR does
 *                          not make is made by the executor (a read; a write it cannot
 *                          make, having no value, is only reported), an IR access no cycle
 *                          names is made at the current cycle, and a rise of an interrupt
 *                          line is seen exactly when it is at or before the table's poll
 *                          cycle. The run is the processor as the table describes it.
 *   UAM_STEPPED_CHECK      the IR decides where the two disagree: accesses the table alone
 *                          names are not made, an IR access no cycle names is made where
 *                          the walk stands (as in the reference mode), the poll is the
 *                          model's sample point (isa.h, irq_sample). A run then differs
 *                          from the bus-timed interpreter's only where an offset differs
 *                          from the table's cycle.
 * In both, accesses both name are made at the table's cycle, the instruction takes the
 * cycles the IR charged (a table that gives more: those are not walked), and every
 * disagreement is reported to the placement's callback (uam_stepped_diff).
 *
 * Snapshots: the executor saves nothing (it holds nothing between instructions, and a
 * snapshot is taken between instructions). In the reference mode the poll's decision is
 * made at the instruction's end and left in the hart's bus timing state as the core's
 * hold rule reads it (a rise the poll did not see is a stamp the model's sample point
 * holds, one it saw is none), so a snapshot there restores the same on any executor.
 */
#ifndef UAM_STEPPED_H
#define UAM_STEPPED_H

#include <stdbool.h>
#include <stdint.h>

#include "uam/hart.h"

/* What a bus cycle does. READ, WRITE, IO_READ and IO_WRITE are the data cycles, matched
 * against the IR's accesses (a read against a load, a write against a store, by address);
 * the others make no access a device sees. An ISA whose I/O space is a window of its bus
 * (the Z80's ports at UAM_Z80_IO_BASE, uam/isa/z80.h) gives an I/O cycle the bus address
 * the access goes to; the kind says which space it is to a reader of the plan and of the
 * disagreements, the match is by that address. For steals (isa.h, steal_halts) an I/O
 * read is a read and an I/O write a write; FETCH, REFRESH and INTERNAL are other cycles. */
typedef enum uam_bus_cycle_kind {
    UAM_BC_INTERNAL,   /* nothing a device sees (an internal operation) */
    UAM_BC_FETCH,      /* an instruction fetch, or a read of the code stream: not an access */
    UAM_BC_READ,       /* a data read at addr (dummy: its value dropped) */
    UAM_BC_WRITE,      /* a data write at addr (dummy: not the result, e.g. a byte written back) */
    UAM_BC_REFRESH,    /* a memory refresh the processor drives (the Z80's after an opcode
                        * fetch, at addr): not an access, as a fetch is not */
    UAM_BC_IO_READ,    /* a read of the I/O space at bus address addr */
    UAM_BC_IO_WRITE,   /* a write of the I/O space at bus address addr */
} uam_bus_cycle_kind;

typedef struct uam_bus_cycle {
    uint8_t  kind;     /* uam_bus_cycle_kind */
    uint8_t  dummy;    /* 1: the processor drops what it reads, or writes what is not the result */
    uint8_t  what;     /* the table's name for the address (uam_bus_table.what_name) */
    uint8_t  size;     /* bytes (0 taken as 1) */
    uint32_t addr;     /* the address on the bus (FETCH, READ, WRITE) */
} uam_bus_cycle;

#define UAM_BUS_PLAN_MAX 32u

/* An instruction's bus cycles, from cycle 0 (the first of the instruction: on the 6502 the
 * opcode fetch, on the Z80 the first T-state of its first opcode fetch). A cycle's access
 * is made in it: its time is the instruction's start plus the cycle (plus the stalls and
 * steals taken before it). `poll` is the last cycle whose changes the instruction's
 * interrupt poll sees: a line raised by an access in cycle k, or by a timer due at the
 * instruction's start plus k, is seen at the instruction's end iff k <= poll; a later one
 * only after the next instruction. poll < n. An instruction here is what an IMARK begins,
 * a continuation's (ir.h, UAM_IMARK_CONT) included: its own plan, its own cycles (a
 * continuation's end decides no poll, as no interrupt is taken there). */
typedef struct uam_bus_plan {
    uint8_t       n;
    uint8_t       poll;
    uam_bus_cycle c[UAM_BUS_PLAN_MAX];
} uam_bus_plan;

#define UAM_BUS_TABLE_STATE 64u

/*
 * A bus-cycle table of one ISA. `begin` is called when an instruction starts, the hart's
 * registers and pc as at its start: it keeps what it needs in `st` (UAM_BUS_TABLE_STATE
 * bytes; code bytes through uam_stepped_peek). `plan` gives the instruction's cycles,
 * given the values of the reads made so far in it: val[k] is the value read in cycle k
 * where bit k of `known` is set. A cycle whose address or existence depends on a read not
 * yet known may be anything: the executor plans again after every read, and trusts a plan
 * only up to and including the first read whose value it does not know.
 */
typedef struct uam_bus_table {
    const char *isa;    /* the ISA's name (uam_isa.name); sealing refuses another */
    void       *ctx;
    void      (*begin)(const struct uam_bus_table *t, uam_hart *h, void *st);
    void      (*plan)(const struct uam_bus_table *t, const void *st, const uint64_t *val,
                      uint64_t known, uam_bus_plan *out);
    const char *(*what_name)(unsigned what);   /* NULL: numbers */
} uam_bus_table;

/* A byte of h's address space read as a debugger does (no device sees it): for a table's
 * `begin`, which reads the instruction's bytes. */
uint8_t uam_stepped_peek(uam_hart *h, uint64_t addr);

typedef enum uam_stepped_mode {
    UAM_STEPPED_REFERENCE,
    UAM_STEPPED_CHECK,
} uam_stepped_mode;

/* A disagreement between the table and what the IR did, at one instruction. */
typedef enum uam_stepped_diff_kind {
    UAM_SD_TABLE_ONLY,    /* a read the table names that the IR does not make (made in the
                           * reference mode, at its cycle) */
    UAM_SD_UNMADE_WRITE,  /* a write the table names that the IR does not make (never made) */
    UAM_SD_IR_ONLY,       /* an IR access no cycle of the table names */
    UAM_SD_OFFSET,        /* an access both name, at another cycle in the IR (its offset) */
    UAM_SD_CYCLES,        /* the instruction's cycles: the table's against what the IR charged */
    UAM_SD_SAMPLE,        /* a rise the table's poll and the model's sample point decide apart */
} uam_stepped_diff_kind;

typedef struct uam_stepped_diff {
    uint8_t  kind;        /* uam_stepped_diff_kind */
    uint8_t  what;        /* the table's name of the address (TABLE_ONLY, UNMADE_WRITE, OFFSET) */
    bool     write;
    int      cycle;       /* the table's cycle (CYCLES: its count; SAMPLE: its poll) */
    int      ir;          /* the IR's (OFFSET: its offset, -1 none; CYCLES: its count; SAMPLE:
                           * the cycle of the rise) */
    uint64_t pc;          /* the instruction's */
    uint64_t start;       /* its first cycle (hart cycles) */
    uint64_t moved;       /* the cycles of its stalls and steals before the cycle reported (so
                           * TABLE_ONLY's read was made at start + moved + cycle) */
    uint64_t icount;      /* the hart's count with it */
    uint64_t addr;
} uam_stepped_diff;

typedef void (*uam_stepped_diff_fn)(void *ctx, const uam_stepped_diff *d);

/*
 * Place the stepped interpreter on h (before sealing; NULL table: remove it). Sealing
 * refuses it, naming the hart, on a hart without bus timing (and so on every hart bus
 * timing refuses) and with a table of another ISA. `diff` (may be NULL) is told every
 * disagreement as it is found. UAM_ERR_SEALED after sealing, UAM_ERR_INVALID for a mode
 * that is none.
 */
uam_status uam_hart_set_stepped(uam_hart *h, const uam_bus_table *t, uam_stepped_mode mode,
                                uam_stepped_diff_fn diff, void *ctx);
bool       uam_hart_stepped(const uam_hart *h);

/* What it has done since placement: instructions stepped, cycles walked, accesses the
 * executor made of its own (the reference mode's table-only reads), disagreements, steals
 * taken inside an instruction, calls an instrument answered (of the instructions). */
typedef struct uam_stepped_stats {
    uint64_t insns, cycles, own_reads, diffs, steals, answered;
} uam_stepped_stats;
void uam_hart_stepped_stats(const uam_hart *h, uam_stepped_stats *out);

/* The core's (stepped.c): the hart's blocks in the stepped form (the bus form hands them
 * over), what sealing refuses of a placement (NULL: nothing), and the placement freed with
 * the hart. */
const char *uam_stepped_misfit(const uam_hart *h);
void        uam_stepped_free(uam_hart *h);
/* The instruction being stepped is a call that an instrument answered (exec/call.c): it takes
 * its cycles (compared with the table's), and makes none of the accesses the table names. */
void        uam_stepped_answered(uam_hart *h);

#endif /* UAM_STEPPED_H */
