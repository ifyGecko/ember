/*
 * uam/isa/spu.h - Public face of the SPU ISA module.
 *
 * The Synergistic Processor Unit of the Cell Broadband Engine Architecture: 128 registers
 * of 128 bits, every instruction a SIMD one, big-endian, no address translation and no
 * privilege levels. References are to its two public documents: "Synergistic Processor Unit
 * Instruction Set Architecture" Version 1.2 (the ISA) and "Cell Broadband Engine
 * Architecture" Version 1.02 (the CBEA). "The ABI" is the "SPU Application Binary Interface
 * Specification", Version 1.9.
 *
 * Memory. An SPU executes from and loads and stores in its local store alone, which the
 * board maps as RAM at address 0 of the hart's address space (a space of the hart's own,
 * uam_hart_set_space, where the machine has other processors). Its size is the model's
 * (ls_size, a power of two; 256 KiB in uam_spu_base): every address, a program counter
 * included, is taken modulo it, as the ISA's LSLR does (ISA 3), and the low 4 bits of a
 * load's or a store's are ignored. So an access never leaves the local store and never
 * faults while the board maps all of it.
 *
 * Running and stopping (CBEA 8.5). A hart runs from reset, or with start_stopped waits to be
 * started. It stops by itself at `stop` and `stopd`, at a halt instruction whose condition
 * holds and at an invalid instruction, and when asked (uam_spu_request_stop); it then waits,
 * and only uam_spu_run or a reset sets it going. Stopping is ordinary: stop and stopd are no
 * exceptions. A halt and an invalid instruction are (UAM_EXC_TRAP with a cause of
 * uam_spu_exc), so that exception hooks, traces and a fuzzer see them; the SPU has no
 * handler for them, and they stop it. A machine whose harts are all stopped and that has
 * nothing else to do ends its run as a deadlock (UAM_STOP_DEADLOCK).
 *
 * Every instruction of the ISA is implemented. The double-precision compares and dftsv, which
 * it calls optional, stop the hart as invalid ones do unless the model has them
 * (UAM_SPU_OPT_DFCMP). There are no special-purpose registers behind mfspr and mtspr. Not
 * here: isolation (CBEA 11), which is optional too.
 *
 * Channels (CBEA 9). The SPU's own are the hart's: events (channels 0, 1, 2 and 11), signal
 * notification (3 and 4), the decrementer (7 and 8), the machine state and SRR0 (13 to 15)
 * and the mailboxes (28 to 30). The other side of them, which the CBEA gives to other
 * processors as registers, are functions below. The memory flow controller's channels and the
 * reserved ones belong to devices that offer them: the port ends "mfc" and "channel"
 * (uam/isa/spu_port.h). An rdch or wrch that finds a count of 0 waits, as a processor waits for
 * an interrupt, and is executed again when the count is another; each attempt is an
 * instruction of the hart's time. On a channel that does not exist or goes the other way they
 * stop the hart (UAM_SPU_EXC_CHANNEL), and rchcnt gives 0. Traces and observers of system
 * registers see the accesses, with the channel's number as the register's.
 *
 * The hart has more port ends, which a board may leave open: it needs "inbox-read",
 * "outbox-written" and "outbox-intr-written", notify ends called when the SPU reads its
 * inbound mailbox or writes an outbound one, with the number of entries then in it, and
 * "stopped", called with the status whenever the hart stops, for whatever reason; and it
 * offers "events" (type "spu-events"), for the devices behind the channels.
 *
 * Interrupts (ISA 12). While they are enabled and the count of channel 0 is not 0, the hart
 * goes to address 0 before its next instruction, whose address SRR0 gets, with interrupts
 * disabled. An rdch or wrch that waits is that next instruction, and iret comes back to it.
 * Interrupts are enabled and disabled by the E and D bits of the indirect branches, before
 * the target executes, and by uam_spu_run. bisled looks at the same count.
 *
 * Floating point is computed in integers: the same bits on every host. Double precision is
 * IEEE 754's with the choices the ISA offers (9.2) taken so: denormal operands read as zeros,
 * and every NaN result the default one, each with its flag in the FPSCR. The ISA defines the
 * single-precision results exactly but for the estimates frest and frsqest, of which it gives
 * the format and the accuracy that a sequence of instructions reaches with them. Their values
 * here are ember's own, within all that the ISA says of them, and not those of any processor
 * (spu_fp.c has the rule): a guest that depends on an estimate's exact bits gets others.
 *
 * Time. Every instruction is one tick of the instruction clock, or one cycle of a cycle
 * clock: the documents give no timing.
 */
#ifndef UAM_ISA_SPU_H
#define UAM_ISA_SPU_H

#include "uam/isa.h"
#include "uam/isa/spu_port.h"

extern const uam_isa uam_isa_spu;

/* uam_spu_config.options */
#define UAM_SPU_OPT_DFCMP 1u   /* dfceq, dfcgt, dfcmeq, dfcmgt and dftsv, which the ISA makes
                                * optional; without it they are invalid instructions */

/* uam_spu_config.signal_or, uam_spu_set_signal_modes: the signal notification registers that
 * collect what is written to them with OR; the others keep the last value (CBEA 16.4) */
#define UAM_SPU_SIGNAL_OR_1 1u
#define UAM_SPU_SIGNAL_OR_2 2u

#define UAM_SPU_MAILBOX_MAX 16u   /* the deepest mailbox a model can have */

typedef struct uam_spu_config {
    const char *name;
    uint32_t    ls_size;         /* the local store's size in bytes: a power of two from 4 KiB
                                  * to 2 GiB. LSLR is ls_size - 1 */
    uint32_t    options;         /* UAM_SPU_OPT_* */
    bool        start_stopped;   /* a reset leaves the hart stopped, for uam_spu_run */
    uint32_t    dec_div;         /* the decrementer counts once every so many counts of the
                                  * hart's clock (uam/clock.h). 0 here and for a depth:
                                  * uam_spu_base's */
    uint32_t    inbox;           /* the mailboxes' depths, up to UAM_SPU_MAILBOX_MAX: the */
    uint32_t    outbox;          /* CBEA leaves them to the implementation */
    uint32_t    outbox_intr;
    uint32_t    signal_or;       /* UAM_SPU_SIGNAL_OR_* a reset sets */
    bool        abi_start;       /* a reset leaves r1 as the ABI gives it to a program: the
                                  * stack pointer ls_size - 0x30 in word 0, and that many
                                  * bytes of available stack in word 1. False: 0, as every
                                  * other register but the next two */
    uint32_t    args[2];         /* what a reset puts in word 0 of r3 and r4, the ABI's first
                                  * two argument registers */
} uam_spu_config;

/* 256 KiB of local store, no optional instruction, running from reset, a decrementer at the
 * clock's rate, an inbound mailbox of 4 entries and outbound ones of 1, signals that replace. */
extern const uam_spu_config uam_spu_base;

/* Select the model of an SPU hart (uam_spu_base without this call), before sealing.
 * UAM_ERR_INVALID if hart is no SPU or cfg is malformed; UAM_ERR_SEALED once the world is
 * sealed (the model stands). */
uam_status            uam_spu_configure(uam_hart *hart, const uam_spu_config *cfg);
/* The model in effect, or NULL if hart is no SPU. */
const uam_spu_config *uam_spu_config_of(uam_hart *hart);

/* uam_spu_status: the bits of the SPU Status Register (CBEA 8.5.2) that this module has. */
#define UAM_SPU_STATUS_RUNNING  0x01u   /* R */
#define UAM_SPU_STATUS_STOPPED  0x02u   /* P: stopped by stop or stopd; the code is valid */
#define UAM_SPU_STATUS_HALTED   0x04u   /* H: by a halt instruction */
#define UAM_SPU_STATUS_WAITING  0x08u   /* W: waits for a channel, or did when it was stopped */
#define UAM_SPU_STATUS_STEPPED  0x10u   /* S: after an instruction in single-step mode */
#define UAM_SPU_STATUS_INVALID  0x20u   /* I: by an invalid instruction */
#define UAM_SPU_STATUS_CHANNEL  0x40u   /* C: by an invalid channel instruction */
#define UAM_SPU_STATUS_CODE_SHIFT 16u   /* the 14-bit stop and signal type, with STOPPED */
#define UAM_SPU_STOPD_CODE      0x3FFFu /* stopd's */

/* Causes of the exceptions (uam_exception.cause, kind UAM_EXC_TRAP). */
typedef enum uam_spu_exc {
    UAM_SPU_EXC_INVALID = 1,   /* an invalid instruction; tval is its word. The next pc is
                                * the instruction's own */
    UAM_SPU_EXC_HALT    = 2,   /* a halt instruction's condition held; the next pc is the
                                * instruction after it, of which none has run */
    UAM_SPU_EXC_CHANNEL = 3,   /* rdch or wrch of a channel that does not exist or not in that
                                * direction; tval is the word, the next pc its own */
} uam_spu_exc;

/*
 * Run control: what the registers a main processor sees do (CBEA 8.5), as calls a device or
 * a board makes, from its machine's thread or between runs. They return UAM_ERR_INVALID, 0
 * or do nothing for a hart that is no SPU.
 *
 * uam_spu_run starts a stopped hart at npc, a value of the SPU Next Program Counter Register
 * (CBEA 8.5.3): a local store address, whose bit 0 says whether interrupts are enabled and
 * bit 1 is ignored. The stop's status bits are cleared. UAM_ERR_INVALID for a hart that is
 * running, and inside a call of the "stopped" port. To continue where the hart stopped, pass
 * uam_spu_next_pc.
 *
 * uam_spu_set_single_step is the single-step mode of the SPU Privileged Control Register (CBEA
 * 16.1): while it is on, a hart that is started executes one instruction and stops with
 * UAM_SPU_STATUS_STEPPED, beside any other reason of that instruction's. One that waits for
 * a channel is not over until it is done; an interrupt that is due comes before it. The mode
 * counts for a hart from its next start on, and a reset ends it. The hart stops as its run
 * goes on behind the instruction: a uam_machine_run that ends there by its limit of
 * instructions leaves the stop to the next one.
 *
 * uam_spu_request_stop stops a running hart before its next instruction; its status then has
 * no reason in it. An instruction that is under way (the caller is a device it accesses) is
 * finished first. A pc hook of the hart itself that calls it returns UAM_HOOK_STOP as well:
 * after one that returns UAM_HOOK_CONTINUE the run loop executes the block at the hook
 * before it looks whether the hart waits.
 *
 * uam_spu_next_pc is what a stopped hart would continue with, in the form uam_spu_run takes:
 * after stop and stopd the address of the instruction behind them.
 */
uam_status uam_spu_run(uam_hart *hart, uint32_t npc);
void       uam_spu_request_stop(uam_hart *hart);
uint32_t   uam_spu_status(uam_hart *hart);
uint32_t   uam_spu_next_pc(uam_hart *hart);
void       uam_spu_set_single_step(uam_hart *hart, bool on);

/*
 * The other side of the channels (CBEA 8.6, 8.7): what another processor's accesses to these
 * registers do, as calls a device or a board makes, as above. Every one that changes a
 * channel's count wakes a hart that waits for it.
 *
 * uam_spu_inbox_put writes the SPU Inbound Mailbox; false, nothing written, when it is full
 * (the CBEA asks software to look first and does not say what happens then).
 * uam_spu_outbox_get and _intr_get read the outbound mailboxes; false when empty.
 * uam_spu_mailbox_status is the SPU Mailbox Status Register: entries in the outbound interrupt
 * mailbox in bits 0xFF0000, free ones in the inbound in 0xFF00, entries in the outbound in 0xFF.
 *
 * uam_spu_signal writes signal notification register n, 1 or 2; uam_spu_signal_value reads it
 * without taking it.
 *
 * uam_spu_raise_events makes these events (UAM_SPU_EVENT_*, uam/isa/spu_port.h) happen: the
 * privileged attention event, or one of a channel a device serves. The hart raises those of
 * its own channels itself.
 */
bool       uam_spu_inbox_put(uam_hart *hart, uint32_t v);
bool       uam_spu_outbox_get(uam_hart *hart, uint32_t *v);
bool       uam_spu_outbox_intr_get(uam_hart *hart, uint32_t *v);
uint32_t   uam_spu_mailbox_status(uam_hart *hart);
void       uam_spu_signal(uam_hart *hart, unsigned n, uint32_t v);
uint32_t   uam_spu_signal_value(uam_hart *hart, unsigned n);
void       uam_spu_set_signal_modes(uam_hart *hart, uint32_t modes);
uint32_t   uam_spu_signal_modes(uam_hart *hart);
void       uam_spu_raise_events(uam_hart *hart, uint32_t events);

#endif /* UAM_ISA_SPU_H */
