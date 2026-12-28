/*
 * spu.h - Internal definitions shared by the SPU lifter and system code.
 * Not part of the public interface.
 */
#ifndef UAM_SPU_INTERNAL_H
#define UAM_SPU_INTERNAL_H

#include "spu_opc.h"
#include "uam/isa/spu.h"

#define SPU_NREGS 128u

/*
 * Register file. Register n is one 128-bit integer in little-endian byte order, as every
 * other register of ember's is (the x86 XMM and the PowerPC vector registers too): the
 * architecture's byte 0, the most significant, is at the highest address. Its two
 * doublewords are what the lifter reads and writes; the preferred slot is the high half of
 * the high one. The FPSCR lies the same way behind the registers.
 */
#define SPU_R_OFF(n)     (16u * (n))
#define SPU_R_HI(n)      (SPU_R_OFF(n) + 8u)         /* bytes 0-7 */
#define SPU_R_LO(n)      SPU_R_OFF(n)                /* bytes 8-15 */
#define SPU_R_WORD(n, k) (SPU_R_OFF(n) + 12u - 4u * (k))   /* word element k; 0: the preferred slot */
#define SPU_R_BYTE(n, k) (SPU_R_OFF(n) + 15u - (k))  /* byte element k */
#define SPU_FPSCR        SPU_NREGS                   /* as a register number of the above */
#define SPU_REGFILE_SIZE (16u * (SPU_NREGS + 1u))

/* System register ids (SYSRD/SYSWR). */
enum {
    SPU_SYS_STOP = 1,   /* write a stop and signal type: the hart is stopped (WAIT follows) */
    SPU_SYS_IE,         /* interrupts enabled, 0 or 1 */
    SPU_SYS_SRR0,       /* Save-and-Restore Register 0, iret's target */
};

/* ISA-private hart state. */
typedef struct spu_state {
    uam_spu_config cfg;
    bool     running;
    uint32_t why;         /* the UAM_SPU_STATUS_ bits but RUNNING, with the stop's code */
    uint32_t srr0;
    bool     int_enable;
} spu_state;

static inline spu_state *spu_st(uam_cpu *cpu) { return (spu_state *)cpu->isa_state; }

/* An address as a program counter: in the local store, of a word. */
static inline uint32_t spu_pc(const spu_state *s, uint64_t a)
{
    return (uint32_t)a & (s->cfg.ls_size - 1) & ~UINT32_C(3);
}

/* spu_lift.c */
uam_status spu_lift(uam_lift_ctx *lc);

#endif /* UAM_SPU_INTERNAL_H */
