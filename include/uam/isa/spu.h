/*
 * uam/isa/spu.h - Public face of the SPU ISA module.
 *
 * The Synergistic Processor Unit of the Cell Broadband Engine Architecture: 128 registers
 * of 128 bits, every instruction a SIMD one, big-endian, no address translation and no
 * privilege levels. References are to its two public documents: "Synergistic Processor Unit
 * Instruction Set Architecture" Version 1.2 (the ISA) and "Cell Broadband Engine
 * Architecture" Version 1.02 (the CBEA).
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
 * Implemented so far: every load and store, constant formation, integer, logical, shift,
 * rotate and compare instruction (ISA 3 to 7), floating point (ISA 9) and the moves to and
 * from the FPSCR, the branches but bisled (with their D and E bits) and hints, the halts,
 * stop, nop, sync and dsync, iret, and the moves to and from special-purpose registers, of
 * which there are none. Any other instruction stops the hart as an invalid one does: channels
 * and bisled. So do the instructions that the ISA calls optional, the double-precision
 * compares and dftsv, unless the model has them (UAM_SPU_OPT_DFCMP).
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

extern const uam_isa uam_isa_spu;

/* uam_spu_config.options */
#define UAM_SPU_OPT_DFCMP 1u   /* dfceq, dfcgt, dfcmeq, dfcmgt and dftsv, which the ISA makes
                                * optional; without it they are invalid instructions */

typedef struct uam_spu_config {
    const char *name;
    uint32_t    ls_size;         /* the local store's size in bytes: a power of two from 4 KiB
                                  * to 2 GiB. LSLR is ls_size - 1 */
    uint32_t    options;         /* UAM_SPU_OPT_* */
    bool        start_stopped;   /* a reset leaves the hart stopped, for uam_spu_run */
} uam_spu_config;

/* 256 KiB of local store, no optional instruction, running from reset. */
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
#define UAM_SPU_STATUS_INVALID  0x20u   /* I: by an invalid instruction */
#define UAM_SPU_STATUS_CODE_SHIFT 16u   /* the 14-bit stop and signal type, with STOPPED */
#define UAM_SPU_STOPD_CODE      0x3FFFu /* stopd's */

/* Causes of the exceptions (uam_exception.cause, kind UAM_EXC_TRAP). */
typedef enum uam_spu_exc {
    UAM_SPU_EXC_INVALID = 1,   /* an invalid instruction; tval is its word. The next pc is
                                * the instruction's own */
    UAM_SPU_EXC_HALT    = 2,   /* a halt instruction's condition held; the next pc is the
                                * instruction after it, of which none has run */
} uam_spu_exc;

/*
 * Run control: what the registers a main processor sees do (CBEA 8.5), as calls a device or
 * a board makes, from its machine's thread or between runs. They return UAM_ERR_INVALID, 0
 * or do nothing for a hart that is no SPU.
 *
 * uam_spu_run starts a stopped hart at npc, a value of the SPU Next Program Counter Register
 * (CBEA 8.5.3): a local store address, whose bit 0 says whether interrupts are enabled and
 * bit 1 is ignored. The stop's status bits are cleared. UAM_ERR_INVALID for a hart that is
 * running. To continue where the hart stopped, pass uam_spu_next_pc.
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

#endif /* UAM_ISA_SPU_H */
