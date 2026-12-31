/*
 * uam/isa.h - The ISA module interface.
 *
 * An ISA module turns guest machine code into UAM-IR and supplies the
 * architecture's privileged semantics. It is the only place that knows the
 * guest instruction set. It never sees devices or the bus directly:
 *   - code is fetched through uam_lift_ctx.fetch
 *   - interrupts arrive through irq_input (wired by the board)
 *   - faults and traps arrive through take_exception
 *
 * Dependencies: ir.h, cpu.h, state.h.
 */
#ifndef UAM_ISA_H
#define UAM_ISA_H

#include <stdio.h>

#include "uam/cpu.h"
#include "uam/ir.h"
#include "uam/state.h"

/*
 * Debugger view of an ISA's registers (gdb remote protocol). Registers are
 * numbered as in `target_xml`; the 'g' packet carries registers 0..n_regs-1,
 * each reg_bytes wide, in the byte order of the harts the stub serves (uam_hart_big_endian:
 * of a switchable ISA, the order the hart resets to).
 */
typedef struct uam_gdb_arch {
    const char *target_xml;   /* complete target description */
    unsigned    n_regs;
    unsigned    reg_bytes;
    /* Side-effect-free access by gdb register number; false if unknown. */
    bool (*read_reg)(uam_cpu *cpu, unsigned regno, uint64_t *val);
    bool (*write_reg)(uam_cpu *cpu, unsigned regno, uint64_t val);
    /* Bits of a code address that select an instruction-set state instead of
     * addressing (ARM: bit 0, Thumb). gdb's addresses never carry them: the stub
     * puts a breakpoint at every state of an address, and a pc gdb sets keeps the
     * current state. The executor also clears them to find a block's code bytes
     * (uam_isa_pc_state_bits). 0 for most ISAs. */
    uint64_t pc_state_bits;
    /* Optional, for register files of mixed widths: each register's size in
     * bytes (NULL: all reg_bytes), and access to the ones wider than 64 bits
     * as bytes in target order (an x87 register's 10). */
    const uint8_t *reg_sizes;
    bool (*read_wide)(uam_cpu *cpu, unsigned regno, uint8_t *buf);
    bool (*write_wide)(uam_cpu *cpu, unsigned regno, const uint8_t *buf);
} uam_gdb_arch;

/* What went wrong, delivered to take_exception (docs/uam-isa.md section 9). */
typedef enum uam_exc_kind {
    UAM_EXC_TRAP,             /* TRAP EXCEPTION op: cause/tval are ISA-defined */
    UAM_EXC_FETCH_FAULT,      /* instruction fetch: bus fault at tval (physical side) */
    UAM_EXC_LOAD_FAULT,       /* load: bus fault */
    UAM_EXC_STORE_FAULT,      /* store (also AMO, CAS, store-conditional): bus fault */
    UAM_EXC_LOAD_MISALIGNED,
    UAM_EXC_STORE_MISALIGNED,
    UAM_EXC_SYSREG,           /* SYSRD/SYSWR rejected by sysreg handler */
    UAM_EXC_HELPER,           /* helper reported failure */
    UAM_EXC_FETCH_XLATE,      /* instruction fetch: isa->translate failed for tval */
    UAM_EXC_LOAD_XLATE,       /* load: translation failed (TLB miss, protection, ...) */
    UAM_EXC_STORE_XLATE,      /* store/AMO/CAS/SC: translation failed */
} uam_exc_kind;

/* uam_exception.flags */
enum uam_exc_flag {
    /* The faulting instruction is a continuation (UAM_IMARK_CONT) of the
     * instruction at parent_pc - e.g. it sits in a branch delay slot. ISAs with
     * delay slots restart at parent_pc (MIPS: EPC = branch, Cause.BD = 1); where the
     * parent has completed (x86: the instruction after STI or MOV SS) the fault is the
     * continuation's own. */
    UAM_EXC_F_CONT = 1u << 0,
};

typedef struct uam_exception {
    uam_exc_kind kind;
    unsigned     flags;     /* enum uam_exc_flag */
    uint64_t     pc;        /* pc of the faulting/trapping instruction */
    uint64_t     parent_pc; /* pc of the instruction `pc` continues; == pc if not CONT */
    uint64_t     cause;     /* UAM_EXC_TRAP: ISA cause. *_XLATE: uam_xlate.fault.
                             * FETCH_FAULT: uam_xlate.fault if translate refused
                             * the fetch, 0 for a bus fault. */
    uint64_t     tval;      /* faulting (virtual) address or ISA value */
} uam_exception;

/* Which kind of access an isa->translate call is resolving. DEBUG is a
 * side-effect-free lookup for loaders and debuggers: it must not change ISA
 * state and ignores the current privilege level. */
typedef enum uam_xlate_kind {
    UAM_XLATE_LOAD, UAM_XLATE_STORE, UAM_XLATE_FETCH, UAM_XLATE_DEBUG,
} uam_xlate_kind;

/* Result of isa->translate. */
typedef struct uam_xlate {
    uint64_t paddr;
    /* On UAM_ERR_XLATE: an ISA-defined fault sub-cause (e.g. "no TLB entry"
     * vs "entry invalid" vs "not writable"). The core never interprets it; it
     * is carried to take_exception in uam_exception.cause. */
    uint32_t fault;
    /* The mapping (and permission) for this page can never change at run time,
     * e.g. MIPS kseg0/kseg1. Code translated through a non-fixed mapping is
     * dropped when the ISA calls uam_cpu_xlate_changed(). */
    bool     fixed;
    /* The answer came from the processor's registers alone (a TLB or protection unit held
     * in registers, translation switched off), with no table in guest memory read on the
     * way to it or to the cached entry it came from: it holds until the next
     * uam_cpu_xlate_changed(). Leave it false for a page-table walk. A snapshot restore
     * keeps translated code's links and the data-TLB when nothing else was translated
     * (cpu->xlate_tables); memory going back to the snapshot's contents can then change
     * no cached translation. */
    bool     regs_only;
    /* log2 of the size of the mapping the answer came from when larger than a page
     * (UAM_PAGE_SHIFT); 0 for a page. Needed only from an ISA that calls
     * uam_cpu_xlate_changed_page (cpu.h).
     * Less than UAM_PAGE_SHIFT (and not 0) where the answer does not hold for the whole
     * page: log2 of a size that holds vaddr, in place, within which it does (a page of
     * 1 KiB, a part of a region with rights of its own). Every ISA that has such answers
     * must say so, `fixed` ones too: the JIT then caches none of them, and code fetched
     * through one is translated anew after any change of a mapping. A page whose parts all
     * answer alike is a page: 0 keeps it fast. The core splits an access at the end of a
     * page only, so the loads, stores and fetches of such an ISA must not cross such a part
     * (aligned ones do not). */
    uint8_t  page_shift;
    /* The part of the ISA's translation state this answer depends on, for a hart whose
     * caches are kept: 1..64 in the ISA's own numbering, or 0 for an answer every change
     * drops (uam_cpu_xlate_changed_scopes). Read on such a hart only: an ISA that keeps
     * nothing leaves it 0, and one that keeps may leave it as it found it on any other hart
     * (classic PowerPC, x86 and MIPS set it only on a kept hart). */
    uint8_t  scope;
} uam_xlate;

/* Context handed to lift(): where to emit, and how to read code. */
typedef struct uam_lift_ctx {
    uam_cpu     *cpu;
    uam_builder *b;
    uint64_t     pc;          /* first guest instruction of the block */
    uint32_t     max_insns;   /* block length limit */
    /* Read `size` bytes of code. Records the page in the block. Returns
     * UAM_ERR_FAULT if not fetchable (bus or translation fault; the executor
     * raises the precise fetch exception when the block's first instruction
     * is affected), UAM_ERR_INVALID if the block may not grow onto another
     * page. In both cases end the block before this instruction. */
    uam_status (*fetch)(struct uam_lift_ctx *lc, uint64_t addr, unsigned size, uint64_t *val);
    void        *core;        /* private to the core */
    /* Is a pc hook registered at pc (with its instruction-set bits)? NULL when the
     * executor has none. Ask through uam_lift_hooked(), and only where an instruction
     * would be a continuation (UAM_IMARK_CONT): a hook on an ordinary instruction needs
     * nothing from the lifter. A lifter that can carry the group's state into the next
     * block (cpu->priv) ends the block before a hooked continuation, so the hook fires;
     * a hooked continuation it still emits fails translation (uam_hart_add_pc_hook, hart.h). */
    bool       (*hooked)(struct uam_lift_ctx *lc, uint64_t pc);
    /* Whether the block offers the call instructions that raise no exception
     * (uam_lift_calls). */
    bool         calls;
} uam_lift_ctx;

static inline bool uam_lift_hooked(uam_lift_ctx *lc, uint64_t pc)
{
    return lc->hooked && lc->hooked(lc, pc);
}

/* Is someone listening for the hart's calls (an instrument that answers them, or their
 * trace; calls.h)? Then a lifter whose ISA has uam_isa.lifts_calls puts an offer in front of
 * each call instruction it lifts whole: a helper of the module that may fault and calls
 * uam_cpu_offer_call (cpu.h), which leaves the block where the call was answered, before the
 * instruction changed anything (a register, memory, a deferred write: a handler sees the hart as
 * it stood in front of the instruction). Behind it the instruction as ever. Where nobody listens
 * the block is what it would be without this; the core translates anew when that changes. */
static inline bool uam_lift_calls(const uam_lift_ctx *lc) { return lc->calls; }

/*
 * A register space of the hart that is not memory (x86's MSRs, PowerPC's SPRs and DCRs,
 * Xtensa's external registers): the hart's own address space, placed when a board first
 * asks for it (uam_hart_reg_space, hart.h), holding the device regions the board maps
 * there. Register n is at address n * width and is accessed `width` bytes wide,
 * little-endian. The module reaches it with uam_cpu_reg_space_read / _write (the core's
 * uam/bus.h, for ISA modules only: an access the hart masters, made from the module's own
 * helpers and system register ops, which count it: ir.h uam_helper_desc.accesses and
 * sysreg_accesses below), passing the index of the space in its table.
 */
typedef struct uam_isa_reg_space {
    const char *name;         /* "msr": the space is named "<hart>.msr" */
    unsigned    width;        /* bytes: 1, 2, 4 or 8 */
} uam_isa_reg_space;

/*
 * The byte order an ISA module declares. A hart's order (uam_hart_big_endian, and
 * cpu->endian for the module) is the order of its instruction fetch (unless the module
 * fixes the fetch order, fetch_endian) and the data order that a board, the debugger's
 * register view, MMIO rules and fuzz routes assume.
 *   LITTLE, BIG: fixed; every hart of the ISA has it.
 *   CHOSEN:      either, a parameter of the hart set before sealing
 *                (uam_hart_set_big_endian; little-endian unless the board says big) and
 *                fixed from then on: the module reads cpu->endian at reset and bakes it
 *                into what it lifts.
 *   SWITCHABLE:  the guest may change it while it runs; the module keeps the current
 *                order in its privilege key (cpu->priv), and the hart's parameter is the
 *                order the module resets to.
 */
typedef enum uam_byte_order {
    UAM_ORDER_LITTLE,
    UAM_ORDER_BIG,
    UAM_ORDER_CHOSEN,
    UAM_ORDER_SWITCHABLE,
} uam_byte_order;

struct uam_call;   /* calls.h */

typedef struct uam_isa {
    const char             *name;
    unsigned                addr_width;    /* 32 or 64 */
    uam_byte_order          byte_order;
    /* Optional: the byte order of instruction fetch whatever the hart's order (ARM BE8:
     * little-endian code under big-endian data). 0: the hart's order. */
    unsigned                fetch_endian;
    size_t                  regfile_size;  /* bytes */
    /* Optional: bytes behind them that a block's GET, PUT and VOP may use as well, for what an
     * instruction needs between its first op and its last. They are no state: in no snapshot,
     * digest or view of the registers, and an instruction reads there only what it wrote. */
    size_t                  regfile_scratch;
    const uam_regdesc      *regs;
    size_t                  n_regs;
    uam_helper_table        helpers;

    uam_status (*init)(uam_cpu *cpu);              /* allocate isa_state */
    void       (*fini)(uam_cpu *cpu);
    void       (*reset)(uam_cpu *cpu, uint64_t entry);

    /* Lift one block starting at lc->pc. Must emit at least one instruction
     * (or return UAM_ERR_FAULT if the first fetch fails). */
    uam_status (*lift)(uam_lift_ctx *lc);

    /* Enter the guest exception handler for a synchronous event. */
    void       (*take_exception)(uam_cpu *cpu, const uam_exception *exc);
    /* Between blocks: if an enabled interrupt is pending, enter it; return true if taken.
     * Executors only ask again after an exit request: any state change that can make
     * this newly return true (an interrupt-enable or software-interrupt sysreg write)
     * must call uam_cpu_request_exit(), and so must a change of cpu->priv outside a
     * helper or exception. (Line changes through uam_cpu_irq_sink already do.) The JIT
     * chains blocks on this guarantee, so a missing request delays the interrupt. */
    bool       (*irq_take)(uam_cpu *cpu);
    /* WAIT wake condition (pending & enabled, regardless of global enable). */
    bool       (*irq_wakeup)(uam_cpu *cpu);
    /* An interrupt input line changed level. */
    void       (*irq_input)(uam_cpu *cpu, unsigned line, int level);

    uam_status (*sysreg_read)(uam_cpu *cpu, uint32_t id, uint64_t *val);
    uam_status (*sysreg_write)(uam_cpu *cpu, uint32_t id, uint64_t val);

    /* Optional virtual-to-physical address translation. NULL means the guest
     * uses physical addresses directly (e.g. RISC-V M-mode). Architectures
     * with fixed segments or a TLB (e.g. MIPS kseg/TLB) set this; the executor
     * calls it for every fetch, load and store (except UAM_ACC_PHYS accesses).
     * On failure it returns UAM_ERR_XLATE with out->fault set, and the access
     * raises UAM_EXC_{FETCH,LOAD,STORE}_XLATE with the virtual address as tval.
     * A fetch the processor refuses for its physical address (x86's SMM
     * code-fetch check) may instead return UAM_ERR_FAULT with out->fault set:
     * it raises UAM_EXC_FETCH_FAULT with that fault as the cause.
     * It must not change ISA state; exception side effects (BadVAddr, ...)
     * belong in take_exception. Whenever a mapping may change, the ISA calls
     * uam_cpu_xlate_changed(cpu); cpu->priv must reflect the privilege the
     * translation depends on (translated code is tagged with it). */
    uam_status (*translate)(uam_cpu *cpu, uint64_t vaddr, uam_xlate_kind kind, uam_xlate *out);
    /* Optional: the part of a cpu->priv value that translate's answers for loads and
     * stores depend on (a pure function of priv). Levels with the same class share the
     * JIT's data-TLB entries; NULL means the whole of priv. */
    unsigned   (*xlate_class)(unsigned priv);
    /* Optional: whether a hart of this ISA, as its model was sealed, gives scopes and
     * calls uam_cpu_xlate_changed_scopes at its switches (UAM_CACHES_KEPT, hart.h). NULL:
     * never. */
    bool       (*keeps_scopes)(const uam_cpu *cpu);

    /* Optional: debugger register access (gdb remote protocol, see gdbstub.h). */
    const uam_gdb_arch *gdb;

    void       (*dump_state)(uam_cpu *cpu, FILE *out);

    /* Optional, together: save / restore the ISA-private hart state
     * (isa_state, including its timers) for snapshots. The core saves the
     * uam_cpu fields itself and calls uam_cpu_xlate_changed() after restore. */
    void       (*save)(uam_cpu *cpu, uam_state_writer *w);
    void       (*restore)(uam_cpu *cpu, uam_state_reader *r);
    /* Optional: a snapshot restore read every record of the machine (its devices' too)
     * into this hart. What the platform derives from the hart's state and holds outside
     * every snapshot (a register page the board moves where a register the core keeps
     * says) is told again here, as the instruction that changed it told it: a restore
     * into a machine that ran on past the snapshot then leaves the snapshot's state. */
    void       (*restored)(uam_cpu *cpu);

    /* Optional: right after irq_take returned true, the interrupt input lines (as
     * numbered for irq_input) that caused the interrupt it entered, as a bitmask.
     * Where the hardware leaves the choice among pending lines to software (MIPS),
     * every pending enabled line. For the interrupt observers (uam_interrupt.lines, hart.h). */
    uint64_t   (*irq_lines)(uam_cpu *cpu);

    /* Optional, multiprocessor machines: `cpu` is about to run and the processor
     * running changes (another ran before it, or a run of several starts with it; the
     * first hart like any other). State the platform keeps once for every processor
     * (a chipset's view of SMRAM, say) is switched to this processor's here, and stays
     * that processor's until another is switched in. */
    void       (*switch_in)(uam_cpu *cpu);

    /* Optional: cpu->pc was set from outside the guest (a hook that emulates a
     * function, a rule's `set pc=`, a debugger) to an address the guest did not branch
     * to. Drop state that carries an instruction group across a block boundary (ARM's
     * IT state): the group does not continue there.
     * A snapshot restore does not call it (the state is restored with the pc). */
    void       (*pc_moved)(uam_cpu *cpu);

    /* Optional: the register file, or state the debugger's register view writes, was
     * written from outside the guest (uam_cpu_regs_written, cpu.h). Recompute cpu->priv and
     * cpu->code_key from the hart's state as the guest's own write of the register would
     * leave them, requesting an exit (uam_cpu_request_exit) where either changed; change
     * nothing else (it runs after every pc hook that fires). NULL: no register the register
     * file or the view writes is in the keys (or the view's writes keep them itself). */
    void       (*regs_written)(uam_cpu *cpu);

    /* Optional: the state the hart makes an access in, as the record of the access a
     * device asks for sees it (uam_device_access, device.h): UAM_ACC_USER in the
     * architecture's least privileged mode, UAM_ACC_SECURE in its secure state (x86:
     * system-management mode). Called only on the way to a device, never on the inline
     * memory path. NULL: an ISA without privilege levels (0). */
    unsigned   (*access_state)(const uam_cpu *cpu);

    /* Optional: the hart's register spaces (uam_isa_reg_space above), n_reg_spaces of
     * them. A board asks for one by name; any other name is refused. */
    const uam_isa_reg_space *reg_spaces;
    unsigned                 n_reg_spaces;

    /* IR profiles this module's lifter may emit (UAM_PROFILE_*, ir.h); 0: base ops only.
     * Every hart of the ISA gets them; sealing refuses a pass placed on such a hart that
     * does not know them (uam_pass.profiles). */
    uint32_t                 profiles;
    /* With UAM_PROFILE_F: the architecture's fixed rules (uam/fp.h; cpu->fp.arch, set at
     * sealing), and the fold of the hart's accumulated flags and reports (cpu->fp.acc,
     * .last, .res) into the module's status register in the register file, with the
     * module's own rules; it clears the words (res where the module's F ops store one). The core calls it (through uam_cpu_fp_fold) before every read of
     * the hart's state from outside native code; the module calls it wherever the guest
     * reads its status register, and before the guest writes the register's flag bits. */
    const struct uam_fp_arch *fp_arch;
    void                     (*fp_fold)(uam_cpu *cpu);

    /* The lifter gives the accesses of its instructions their offsets inside them where
     * uam_lift_bus says the block is bus-timed (ir.h; REDESIGN 23.3): a schedule beside its
     * cost table. Only a hart of such an ISA takes bus timing (uam_hart_set_bus_timing). */
    bool                     bus_timing;
    /* Optional, with bus_timing: how many cycles before an instruction's end a hart of this
     * ISA, as its model was sealed, last samples its interrupt lines (its sample point;
     * REDESIGN 23.4). On a bus-timed hart a line that rises later than the end less this is
     * seen only after the next instruction: the core stamps each rise with the time it is
     * made (an access's, or the time the timer that made it was due) and, at the boundary,
     * asks irq_take nothing and has the next block run one instruction. Read once, at
     * sealing. NULL or 0: at the end (every change made inside an instruction is seen at its
     * boundary, as on every other hart). */
    uint32_t                 (*irq_sample)(const uam_cpu *cpu);
    /* Optional, with irq_sample: the core holds the interrupt at this boundary (a line rose
     * past the sample point of the instruction that just ended; irq_take is not asked here,
     * and the next block runs one instruction). The boundary's poll is taken as having
     * seen nothing of that change: a model whose own latency belongs to this poll (a flag
     * write that delays only the next poll, as the 6502's CLI, SEI and PLP do) spends it
     * here as irq_take would have, so that the hold and its own delay add up only where
     * both apply. Called once a hold, at the boundary it begins at. */
    void                     (*irq_held)(uam_cpu *cpu);
    /* Optional, with bus_timing: the kinds of cycle a steal (uam_hart_steal, hart.h) halts
     * a bus-timed hart of this ISA on, as its model was sealed: UAM_STEAL_READ (a data
     * read of the IR's, a dummy read included), UAM_STEAL_WRITE (a write of the IR's, a
     * dummy write included), UAM_STEAL_OTHER (any other cycle: an opcode or operand
     * fetch, an internal cycle). A steal is taken at the first cycle at or after its time
     * that is of such a kind (REDESIGN 23.4). Read once, at sealing. NULL: every cycle. */
    uint32_t                 (*steal_halts)(const uam_cpu *cpu);
    /* Optional: the most bus accesses an entry of `kind` (uam_entry_kind, below) makes on a
     * hart of this ISA, as its model was sealed: each read or write it makes through the bus
     * (uam_bus_read, uam_bus_write) as the hart, wherever it lands, however the bus splits
     * it (the allowance for each is an access's of up to widest_access bytes, below); a
     * table walk's accesses are not counted: a read as a debugger reads (UAM_ACC_DEBUG)
     * masters nothing, a write marked UAM_ACC_WALK (access.h) stalls nothing.
     * A hart on a cost table (a cycle clock, not unit cost) whose machine declares stalls
     * (uam_device_max_stall, device.h) begins an entry only where it fits before the time
     * limit with the machine's stall allowance for each of these accesses, so that no entry
     * carries the hart past a limit or a world's grant (REDESIGN 23.18): an interrupt is held
     * at its boundary, pending, and taken there when the hart next runs (the core asks
     * irq_wakeup first: a hart for which it is false takes nothing, so irq_take must take
     * only where irq_wakeup is true); an instruction that can raise an exception (its IR has
     * an op that may fault: ir.h, UAM_P_FAULT, a helper with UAM_HELPER_MAY_FAULT) runs only
     * where it and the exception's entry fit, else the hart stops before it; a fetch fault
     * and a requested reset are held at their boundary. No entry charges cycles of its own
     * on any ISA. Read once, at sealing. NULL or 0: an entry of that kind makes no bus access
     * (registers only, a stack of the hart's own). */
    uint32_t                 (*entry_accesses)(const uam_cpu *cpu, unsigned kind);
    /* Optional: the most bus accesses one system register op (ir.h, SYSRD and SYSWR) on
     * register `id` makes as the hart through sysreg_read or sysreg_write: what the board
     * serves in one of the hart's register spaces (uam_isa_reg_space above; PowerPC's
     * implementation SPRs, "spr"), counted as entry_accesses counts. The time limit's rule
     * adds the stall allowance for each, as for a helper's (ir.h, uam_helper_desc
     * accesses). Asked when a block is translated, and before a block run near the time
     * limit, on a hart on a cost table whose machine declares stalls only. NULL or 0: none
     * (registers of the hart's own). */
    uint32_t                 (*sysreg_accesses)(const uam_cpu *cpu, uint32_t id, bool write);
    /* The widest bus access, in bytes (1, 2, 4 or 8; 0: 8), that the accesses counted by
     * entry_accesses, sysreg_accesses and the helpers (ir.h, uam_helper_desc.accesses)
     * make: the allowance for each is that of an access of at most this width (an access
     * the bus serves in pieces, REDESIGN 23.18). An ISA whose entries and helpers move a
     * byte at a time sets 1. */
    uint8_t                  widest_access;

    /* Optional, together: the ISA's call instructions that raise an exception, for the
     * instruments that answer them (calls.h; REDESIGN 26.3). NULL: it has none; an ISA
     * without them and without lifts_calls (below) has no call instruction, and such an
     * instrument is refused on its harts.
     * call_of: whether the trap `exc` (of kind UAM_EXC_TRAP) is a call the hart would
     * deliver to its guest now, before anything of it was entered: *call's cls, number,
     * next and next_known (the core fills the rest in), and *rest, what call_answered needs
     * beside the pc. It changes nothing. False for every other trap, for a breakpoint the
     * hart's state masks, and where the instruction cannot be read back.
     *   next is where the hart goes on after the instruction when nothing branches: a loop
     * the hardware closes behind it counts (Xtensa's LEND). In a branch delay slot
     * next_known is false and next is left as it is.
     * call_answered (optional): the call was answered and the hart goes on at that next (its
     * pc is set): what completing the instruction leaves in the hart beside the pc (ARM's IT
     * state, Xtensa's loop count). Not called where the handler chose another next: then
     * pc_moved is, as after a pc hook that moved the pc. */
    bool       (*call_of)(uam_cpu *cpu, const uam_exception *exc, struct uam_call *call,
                          uint64_t *rest);
    void       (*call_answered)(uam_cpu *cpu, const struct uam_call *call, uint64_t rest);
    /* The ISA has call instructions that raise no exception, which its lifter offers where
     * uam_lift_calls says so (REDESIGN 26.3). What completing one leaves beside the pc is its
     * helper's to do, once uam_cpu_offer_call has returned true. */
    bool         lifts_calls;

    /* Optional, together: the hart's translation as a device asks for it, which
     * uam_hart_offer_dma_map offers (dma_map.h; REDESIGN 26.4). NULL: such an offer is refused
     * by the ISA's name (it translates nothing, or in a way no privilege names).
     * view: where a load (with `store` a store) at vaddr goes at the privilege `priv`, a value
     * of dma_map.h's, whatever the hart is doing: of its state it takes what says how
     * addresses are translated (table bases, address space numbers, a TLB that software
     * fills, control registers), and nothing that an exception's entry or return changes.
     * UAM_OK with out->paddr, and in out->page_shift the log2 of a size that holds vaddr, in
     * place, within which the answer goes on: 0 for a page (UAM_PAGE_SHIFT), and here it may
     * be less than that. Only what the hart itself would translate alike counts: a page where
     * a smaller entry may lie over a part of a larger one. UAM_ERR_XLATE with out->fault,
     * translate's code for the same miss. UAM_ERR_INVALID: the state the answer depends on is
     * not there now; the run stops with a line. *out is zeros before the call; no other field of it is read.
     * It changes nothing: no referenced or changed bit, no entry of a cache or a TLB, no
     * statistic, and it asks no cache of the module's own (what such a cache holds is no part
     * of the hart's state, and differs after a snapshot is restored).
     * view_privs: the bits of `priv` the hart knows, as its model is now. Asked at sealing. */
    uam_status (*view)(uam_cpu *cpu, uint64_t vaddr, bool store, unsigned priv, uam_xlate *out);
    unsigned   (*view_privs)(const uam_cpu *cpu);
} uam_isa;

/* The entries uam_isa.entry_accesses counts. UAM_ENTRY_IRQ: irq_take's (its pushes, vector
 * and descriptor reads, a task switch, whatever it does on the way). UAM_ENTRY_EXC:
 * take_exception's, for any exception the hart can raise (a fault, a TRAP, a software
 * interrupt, and whatever a fault while delivering one brings on: a double fault, a task
 * switch through a gate). UAM_ENTRY_RESET: the ISA's reset's (a vector read), which the core
 * counts twice for each hart of the machine (a reset may reset a hart twice: machine.c). */
enum uam_entry_kind { UAM_ENTRY_IRQ = 0, UAM_ENTRY_EXC = 1, UAM_ENTRY_RESET = 2 };

/* The kinds of cycle a steal halts a hart on (uam_isa.steal_halts). */
#define UAM_STEAL_READ  1u
#define UAM_STEAL_WRITE 2u
#define UAM_STEAL_OTHER 4u
#define UAM_STEAL_ANY   (UAM_STEAL_READ | UAM_STEAL_WRITE | UAM_STEAL_OTHER)

/* The bits of a pc that select an instruction-set state rather than an address
 * (uam_gdb_arch.pc_state_bits), or 0. */
static inline uint64_t uam_isa_pc_state_bits(const uam_isa *isa)
{
    return isa->gdb ? isa->gdb->pc_state_bits : 0;
}

/* The gdb register number of the register `name` (as the ISA's target description names
 * it: "a0", "r3", "eax", "pc", ...). False if the ISA has no such register, or no
 * debugger view. */
bool uam_isa_reg_by_name(const uam_isa *isa, const char *name, unsigned *regno);
/* Call fn with each register's name and number, in the target description's order. */
void uam_isa_reg_names(const uam_isa *isa, void (*fn)(void *ctx, const char *name, unsigned regno),
                       void *ctx);

#endif /* UAM_ISA_H */
