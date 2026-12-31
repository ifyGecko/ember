/*
 * uam/isa/ppc.h - Public face of the PowerPC ISA module.
 *
 * Three descriptors: uam_isa_ppc32, the 32-bit architecture, uam_isa_ppc32v, the same with
 * the vector facility, and uam_isa_ppc64, the 64-bit one (both below). One instruction set;
 * the privileged architecture is chosen per hart by the CPU model (uam_ppc_config.model),
 * the first two on uam_isa_ppc32, the first on uam_isa_ppc32v:
 *
 *   UAM_PPC_MODEL_OEA    the classic operating environment (6xx, 7xx, 74xx, e300,
 *                        e600): MSR with IR/DR, SRR0/SRR1, DAR/DSISR, exception
 *                        vectors at 0 or 0xFFF00000 by MSR[IP], the decrementer
 *                        interrupting when its sign changes, and the MMU of block
 *                        address translation (IBAT/DBAT pairs), sixteen segment
 *                        registers and the hashed page table at SDR1 with its
 *                        referenced and changed bits.
 *   UAM_PPC_MODEL_BOOKE  Book E (Power ISA Book III-E: e500, e200, 440 class): MSR
 *                        with IS/DS address spaces, CE, DE and WE; interrupt vectors
 *                        IVPR | IVORn; SRR0/1, CSRR0/1 for critical interrupts and,
 *                        as configured, MCSRR0/1 (machine check) and DSRR0/1
 *                        (debug); ESR and DEAR; the decrementer with auto-reload, the
 *                        fixed-interval timer and the watchdog (TCR, TSR); debug
 *                        events from DBCR0 (instruction complete, branch taken,
 *                        trap); and an MMU of software-managed TLB arrays searched
 *                        with the PIDs, managed through the architected MAS registers
 *                        (tlbwe, tlbre, tlbsx, tlbivax).
 *
 * Common to both: the user instruction set (integer, branch, condition register,
 * every load/store form, lwarx/stwcx.), the floating-point unit with the FPSCR,
 * the time base, the cache and synchronisation instructions. SPE and the 40x/8xx
 * privileged architectures are not modelled; their instructions take the
 * illegal-instruction program exception. The processor is big-endian.
 *
 * uam_isa_ppc64 takes one model:
 *
 *   UAM_PPC_MODEL_OEA64  the classic operating environment at 64 bits. GPRs, LR, CTR,
 *                        effective addresses, MSR, SRR0/SRR1, DAR and the SPRGs are 64
 *                        bits wide; the doubleword instructions exist (loads and
 *                        stores, ldarx/stdcx., rotates, shifts, multiplies, divides,
 *                        compares and traps), and the word forms leave in a GPR's high
 *                        half what the architecture says; the FPU converts to and
 *                        from doublewords (fctid, fctidz, fcfid). Interrupts are taken
 *                        at 0x0000000000000nnn.
 *
 *   MSR[SF] chooses the computation mode. In 32-bit mode every instruction exists and
 *   gives the GPRs what it gives in 64-bit mode; memory is addressed by, and branches go
 *   to, the low 32 bits of an address, which wraps at 4 GiB; LR, SRR0 and DAR are written
 *   with a zero high half; CR0 by Rc and the CA and OV of additions and subtractions are
 *   those of the low word, and branches test the low word of CTR. Interrupts are taken in
 *   64-bit mode, and rfid returns to either.
 *
 *   With MSR[IR] or MSR[DR] set, addresses are translated by the segment lookaside buffer,
 *   which software fills (slbmte, slbmfee, slbmfev, slbie, slbia; a miss is the instruction
 *   segment interrupt 0x480 or the data segment interrupt 0x380), and the hashed page table
 *   at SDR1, with its referenced and changed bits, 4 KiB pages and the model's large ones
 *   (uam_ppc_config.large_pages, large_pte_lp); a segment's pages all have the segment's
 *   size. tlbie drops its page's translations on every hart of the machine, tlbiel and
 *   tlbia all of their own hart's. With translation off the real address is the
 *   low 62 bits of the effective address, HRMOR being zero. MSR[PR] set by an instruction
 *   brings EE, IR and DR with it. rfi and the segment register instructions are illegal.
 *
 *   The processor is always in hypervisor state: MSR[HV] reads 1, and gives no resource of
 *   its own (no logical partitions, no real mode offset or limit).
 *
 *   MSR[ME] is changed by rfid alone. A reservation survives an interrupt and rfid. A write
 *   that sets the sign of a decrementer that was not negative requests its interrupt. ASR
 *   (SPR 280) is an implementation register like any other the model does not define.
 *
 *   sc takes the system call interrupt whatever its LEV. An exception observer
 *   (uam_machine_add_exc_hook) sees it first, as UAM_EXC_TRAP with the cause UAM_PPC_CAUSE_SC
 *   and LEV in tval: one that answers calls to a hypervisor stops the run, and whoever
 *   started it sets the result registers and the pc past the sc and runs on.
 *
 *   The user instruction set is that of Version 2.01 of the architecture: popcntb and what
 *   else later versions added are illegal, but for the extras (uam_ppc_config.extras).
 *
 *   Results the architecture leaves undefined: mulhw, mulhwu, divw and divwu clear the
 *   high half of rD; a division by zero gives all ones in the quotient's width, the most
 *   negative number divided by -1 itself.
 *
 * The vector facility (AltiVec): 32 vector registers of 128 bits, the VSCR and VRSAVE (SPR
 * 256), MSR[VEC] and the vector-unavailable interrupt (0xF20). A uam_isa_ppc64 hart has it
 * where its model says so (uam_ppc_config.altivec; the registers exist in either case); at
 * 32 bits it is a descriptor of its own, uam_isa_ppc32v, a classic processor. All its instructions are implemented; the
 * data-stream touches are no-ops. The unaligned loads and stores of some implementations are
 * an extra (uam_ppc_config.extras). The floating point is exact and the same on every host,
 * in both modes of VSCR[NJ]; the estimates are accurate values (docs/uam-isa.md 10c), which
 * no processor's need equal.
 * What the architecture leaves undefined: the elements an element load does not name become
 * 0, vsl and vsr take their count from vB's last byte alone, the VSCR's reserved bits stay
 * 0, and the VSCR is 0 after reset. Without the facility every vector instruction is
 * illegal.
 *
 * Interrupt inputs (irq_input line numbers): UAM_PPC_IRQ_INT(0..7) are wired-OR
 * sources of the external interrupt pin (taken while MSR[EE] is set, for as long
 * as any of them is high), UAM_PPC_IRQ_MCP the machine-check pin (rising edge;
 * checkstop while MSR[ME] is clear), UAM_PPC_IRQ_SRESET the classic soft-reset pin
 * (vector 0x100; Book E has no such interrupt and ignores it) and
 * UAM_PPC_IRQ_CINT the Book E critical input (level; taken while MSR[CE] is set).
 * The timers are internal to the processor and advance once every `tb_div`
 * virtual ticks.
 *
 * What differs between implementations is chosen by the board: the CPU model
 * (uam_ppc_configure, after uam_machine_add_hart and before the world is sealed, which
 * resets first; without it the hart is uam_ppc_ref, a classic reference
 * identity that names no implementation; uam_ppc_booke_ref is the Book E one), the
 * implementation-specific special purpose registers (HID0, L2CR, the performance
 * monitor, ...: the hart's "spr" register space; an SPR the architecture does not
 * define and the board does not claim reads back the last value written to it), and on
 * Book E the device control registers (the "dcr" register space), a TLB management
 * interface other than the MAS registers (the hart's port "tlb", with
 * uam_ppc_tlb_read/write/find), and what a watchdog reset does (its ports "reset-core",
 * "reset-chip" and "reset-system").
 */
#ifndef UAM_ISA_PPC_H
#define UAM_ISA_PPC_H

#include "uam/isa.h"
#include "uam/port.h"

extern const uam_isa uam_isa_ppc32;   /* big-endian */
extern const uam_isa uam_isa_ppc32v;  /* the same with the vector facility; classic models only */
extern const uam_isa uam_isa_ppc64;   /* big-endian, 64-bit */

/* True for the PowerPC descriptors, of either width. */
static inline bool uam_ppc_is(const uam_isa *isa)
{
    return isa == &uam_isa_ppc32 || isa == &uam_isa_ppc32v || isa == &uam_isa_ppc64;
}

#define UAM_PPC_IRQ_INT_LINES 8u
#define UAM_PPC_IRQ_INT(n)    ((unsigned)(n))   /* external interrupt sources, wired-OR */
enum uam_ppc_irq_line {
    UAM_PPC_IRQ_SRESET = 8,   /* classic soft reset (vector 0x100), rising edge */
    UAM_PPC_IRQ_MCP    = 9,   /* machine check, rising edge */
    UAM_PPC_IRQ_CINT   = 10,  /* Book E critical input (IVOR0), level */
};

/* uam_exception.cause of a system call (UAM_EXC_TRAP), as an exception observer sees it;
 * tval is the instruction's LEV on uam_isa_ppc64, 0 on uam_isa_ppc32. */
#define UAM_PPC_CAUSE_SC 4u

typedef enum uam_ppc_model {
    UAM_PPC_MODEL_OEA   = 0,
    UAM_PPC_MODEL_BOOKE = 1,
    UAM_PPC_MODEL_OEA64 = 2,    /* uam_isa_ppc64's */
} uam_ppc_model;

/* uam_ppc_config.extras: instructions only some implementations have, illegal without
 * their bit. */
enum {
    UAM_PPC_EXTRA_DBRX = 1u << 0,   /* ldbrx, stdbrx (uam_isa_ppc64 only) */
    UAM_PPC_EXTRA_VLX  = 1u << 1,   /* the unaligned vector loads and stores lvlx, lvrx, stvlx,
                                     * stvrx and lvlxl, lvrxl, stvlxl, stvrxl; needs altivec */
};

/* ---- Book E TLB entries ------------------------------------------------------ */

/* uam_ppc_tlbe.perm */
enum {
    UAM_PPC_TLB_SR = 0x01, UAM_PPC_TLB_UR = 0x02,   /* read: supervisor, user */
    UAM_PPC_TLB_SW = 0x04, UAM_PPC_TLB_UW = 0x08,   /* write */
    UAM_PPC_TLB_SX = 0x10, UAM_PPC_TLB_UX = 0x20,   /* execute */
};

/* One translation: the effective page (epn, 2^size_log2 bytes) in address space ts,
 * for processes whose PID equals tid (tid 0: all), maps to the real page rpn. */
typedef struct uam_ppc_tlbe {
    bool     valid;
    bool     iprot;      /* survives tlbivax and flash invalidation */
    uint8_t  ts;         /* translation space, matched against MSR[IS] / MSR[DS] */
    uint8_t  size_log2;  /* 12 (4 KiB) .. 32 (4 GiB) */
    uint32_t tid;        /* translation ID (14 bits); 0 matches every PID */
    uint32_t epn;        /* effective page address, aligned to the size */
    uint64_t rpn;        /* real page address (up to 36 bits), aligned to the size */
    uint8_t  wimge;      /* W I M G E in bits 4..0 */
    uint8_t  perm;       /* UAM_PPC_TLB_* */
    uint8_t  user;       /* U0-U3 in bits 3..0, X0 X1 in bits 5..4: kept for software */
} uam_ppc_tlbe;

/* A TLB array. Set-associative arrays are indexed by the low page-number bits of the
 * effective address (4 KiB granules); an entry's index is set * ways + way. */
typedef struct uam_ppc_tlb_geom {
    unsigned entries;    /* 0: the array does not exist; at most 1024 */
    unsigned ways;       /* entries per set (== entries: fully associative) */
    uint64_t page_sizes; /* bit n set: pages of 2^n bytes (12 <= n <= 32) */
    bool     iprot;      /* entries can be protected (IPROT) */
} uam_ppc_tlb_geom;

typedef struct uam_ppc_booke_config {
    uam_ppc_tlb_geom tlb[2];     /* TLB0, TLB1 */
    unsigned         pids;       /* PID registers: 1 (PID, SPR 48) or 3 (PID0-2: 48, 633, 634) */
    bool             tsize_pow2; /* MAS1[TSIZE] is 2^n KiB (MMU v2); else 4^n KiB (v1) */
    bool             mcheck_mcsrr; /* machine check: MCSRR0/1 and rfmci; else CSRR0/1 */
    bool             debug_dsrr; /* debug: DSRR0/1 and rfdi; else CSRR0/1 */
    uint8_t          fit_bit[4]; /* time-base bit (0 = least significant) TCR[FP] selects */
    uint8_t          wdt_bit[4]; /* time-base bit TCR[WP] selects */
    bool             period_ext; /* TCR[FPEXT]/[WPEXT] extend FP/WP: bit 63 - (EXT || FP) */
    uam_ppc_tlbe     boot;       /* written to TLB1 entry 0 at reset when valid */
} uam_ppc_booke_config;

#define UAM_PPC_SLB_MAX 64u

/* CPU model. */
typedef struct uam_ppc_config {
    const char   *name;
    uam_ppc_model model;
    uint32_t      pvr;          /* Processor Version Register */
    bool          fpu;          /* floating-point unit present (else FP instructions are illegal) */
    bool          isel;         /* the isel instruction */
    bool          altivec;      /* the vector facility (not on uam_isa_ppc32); false: its
                                 * instructions are illegal and MSR[VEC] stays 0 */
    unsigned      cache_block;  /* bytes dcbz clears: a power of two, 16..128 */
    unsigned      tb_div;       /* virtual ticks per time-base / timer tick, >= 1 */
    unsigned      extras;       /* UAM_PPC_EXTRA_*, those of the descriptor; 0 on uam_isa_ppc32 */
    /* classic (OEA); 0 and false in the 64-bit model, which has neither BATs nor MSR[IP] */
    unsigned      bat_pairs;    /* 4, or 8 with the second set at SPRs 560-575 */
    bool          reset_ip;     /* MSR[IP] at reset: exception vectors at 0xFFF00000 */
    /* 64-bit; 0 in the others */
    unsigned      slb_entries;  /* 32 or 64 */
    uint8_t       large_pages[4]; /* log2 of the page size (13..28) of a segment with L = 1, by
                                 * bits 58:59 of slbmte's RS (0 where the processor has one
                                 * large size: [0] is it); 0: there is none */
    uint8_t       large_pte_lp[4]; /* how a page table entry with L = 1 says each of those sizes:
                                 * the value of the low bits of its LP field (bits 44:51 of the
                                 * second doubleword), as many of them as the size has above 4 KiB
                                 * (8 at most); the bits above them are of the real page number.
                                 * An entry with another value maps no page of the segment. The
                                 * sizes' values must differ in the bits both have. 0 for the only
                                 * size of a processor that has one */
    /* Book E */
    uam_ppc_booke_config booke;
} uam_ppc_config;

/* Classic reference identity: FPU, 4 BAT pairs, 32-byte cache blocks, vectors at
 * 0xFFF00000 at reset, the time base advancing once per virtual tick. */
extern const uam_ppc_config uam_ppc_ref;

/* The classic reference identity with the vector facility: what a uam_isa_ppc32v hart is
 * without uam_ppc_configure. */
extern const uam_ppc_config uam_ppc_vec_ref;

/* Book E reference identity: FPU, isel, a 512-entry 4-way TLB0 of 4 KiB pages and a
 * 16-entry fully associative TLB1 of 4 KiB .. 1 GiB pages (MAS interface v1), one
 * PID, MCSRR0/1 for machine checks, CSRR0/1 for debug, and the boot page mapped:
 * TLB1 entry 0 maps 0xFFFFF000 (4 KiB, supervisor read/write/execute, I, G, IPROT)
 * to itself, around the reset vector 0xFFFFFFFC. */
extern const uam_ppc_config uam_ppc_booke_ref;

/* 64-bit reference identity (what a uam_isa_ppc64 hart is until configured): FPU, isel,
 * 128-byte cache blocks, 64 SLB entries, 16 MiB large pages, no vector facility, no extras,
 * the time base advancing once per virtual tick. */
extern const uam_ppc_config uam_ppc64_ref;

/* Select the CPU model of a PowerPC hart. Takes effect at the next reset; set before
 * sealing. Returns UAM_ERR_INVALID if hart is not a PowerPC hart or cfg is malformed or not
 * one of its descriptor's (another descriptor's model, the vector facility where there are no
 * registers for it);
 * UAM_ERR_SEALED once the world is sealed (the model stands). */
uam_status uam_ppc_configure(uam_hart *hart, const uam_ppc_config *cfg);

/*
 * A hart's view for devices (uam_hart_offer_dma_map, uam/dma_map.h) translates as with
 * MSR[DR] set, on uam_isa_ppc64 for 64-bit addresses, whatever the MSR says. On Book E the MSR
 * also chooses between two address spaces for data (MSR[DS]), which every interrupt sets back
 * to 0: the board says which one the device's addresses are of. This bit beside the
 * privilege: address space 1. Book E models only.
 */
#define UAM_PPC_VIEW_DS 0x100u

/*
 * Implementation-specific special purpose registers: the hart's "spr" register space
 * (uam_hart_reg_space(hart, "spr"), uam/hart.h), where SPR n is the 4 bytes at 4 * n, on
 * uam_isa_ppc64 the 8 bytes at 8 * n
 * (n the architectural number, e.g. 1008 for HID0 on many implementations). mfspr and
 * mtspr of an SPR the architecture does not define read and write it through the device
 * the board maps there, the hart as master (in problem state the access carries
 * UAM_ACC_USER). The device returns UAM_OK when it serves the SPR, UAM_ERR_INVALID to
 * leave it to the default, and any other error when the SPR does not exist (the
 * instruction takes the illegal-instruction program exception). The default, also for
 * what nothing maps: in supervisor state a plain register that reads back what was
 * written (zero after reset), saved in snapshots; in problem state illegal. A board
 * saves the state of the SPRs its devices serve itself (their own records).
 */

/* ---- Book E board interfaces --------------------------------------------------- */

/*
 * Device control registers (mfdcr, mtdcr, mfdcrx, mtdcrx; supervisor only): the hart's
 * "dcr" register space, where DCR n (0 to 1023) is the 4 bytes at 4 * n, read and
 * written through the device the board maps there. Anything but UAM_OK from it, and a
 * DCR nothing maps, makes the instruction illegal.
 */

/*
 * TLB management with another interface than the MAS registers (an implementation
 * whose tlbwe/tlbre take a word select and an index in GPRs, say): the hart's port "tlb",
 * of the type "ppc-tlb" below, which the board joins to a brick of its own that offers
 * it. Each function gets the instruction word (tlbsx: also its effective address) and
 * does the work through uam_ppc_gpr / uam_ppc_set_gpr / uam_ppc_set_cr_field and
 * uam_ppc_tlb_*; a NULL one declines. Return UAM_OK when done, UAM_ERR_ILLEGAL for an
 * illegal instruction, UAM_ERR_INVALID to let the MAS registers handle it (as with the
 * port open).
 */
extern const uam_port_type uam_ppc_port_tlb;

typedef struct uam_ppc_tlb_ops {
    uam_status (*tlbwe)(void *ctx, uam_hart *hart, uint32_t insn);
    uam_status (*tlbre)(void *ctx, uam_hart *hart, uint32_t insn);
    uam_status (*tlbsx)(void *ctx, uam_hart *hart, uint32_t insn, uint32_t ea);
} uam_ppc_tlb_ops;

typedef struct uam_ppc_tlb_ref { uam_port_ref ref; } uam_ppc_tlb_ref;

static inline void uam_ppc_offer_tlb(uam_brick *b, const char *name, const uam_ppc_tlb_ops *ops,
                                     void *ctx)
{
    uam_port_offer(b, name, &uam_ppc_port_tlb, ops, ctx);
}
static inline void uam_ppc_need_tlb(uam_brick *b, const char *name, uam_ppc_tlb_ref *r,
                                    unsigned flags)
{
    uam_port_need(b, name, &uam_ppc_port_tlb, &r->ref, flags);
}
static inline const uam_ppc_tlb_ops *uam_ppc_tlb_ops_of(const uam_ppc_tlb_ref *r)
{
    return (const uam_ppc_tlb_ops *)r->ref.ops;
}

/* TLB entry access by array (0, 1) and index (set * ways + way). A write takes effect
 * for the next access (it invalidates cached translations). */
uam_status uam_ppc_tlb_read(uam_hart *hart, unsigned array, unsigned index, uam_ppc_tlbe *out);
uam_status uam_ppc_tlb_write(uam_hart *hart, unsigned array, unsigned index, const uam_ppc_tlbe *e);
/* The entry that translates ea in space ts for process pid (tid 0 entries match any
 * pid): UAM_OK with *array and *index, or UAM_ERR_XLATE. */
uam_status uam_ppc_tlb_find(uam_hart *hart, uint32_t ea, unsigned ts, uint32_t pid,
                            unsigned *array, unsigned *index);

/* Register access for the handlers above, and for boards; a GPR of either descriptor (a
 * 32-bit one's value is zero-extended when read, cut when written). */
uint64_t uam_ppc_gpr(uam_hart *hart, unsigned n);
void     uam_ppc_set_gpr(uam_hart *hart, unsigned n, uint64_t v);
void     uam_ppc_set_cr_field(uam_hart *hart, unsigned field, unsigned lt_gt_eq_so);

/*
 * The watchdog's reset (TCR[WRC] != 0 when the third time-out comes): the WRC value (1
 * core, 2 chip, 3 system reset), which TSR[WRS] also reports after the reset, picks the
 * hart's port the reset goes to, a notify called with that value: "reset-core",
 * "reset-chip" or "reset-system". The board decides what is reset by joining them,
 * usually to the machine's "reset:cpu" and "reset:system". Left open, the reset is only
 * reported in TSR[WRS].
 */

#endif /* UAM_ISA_PPC_H */
