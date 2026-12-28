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

/* The FPSCR's bits (ISA 9.3), its two doublewords; the others read as 0. Of double precision
 * the rounding modes, bits 20 to 23, and the flags in bits 50 to 55 and 82 to 87; of single
 * precision the flags in the last three bits of each word and, in 116 to 119, those of a
 * division by zero. */
#define SPU_FPSCR_HI_BITS UINT64_C(0x00000F0700003F07)
#define SPU_FPSCR_LO_BITS UINT64_C(0x00003F0700000F07)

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

/* ---- helpers ---- */

enum { SPU_HELPER_DATA, SPU_HELPER_FP, SPU_HELPER_FP64, SPU_HELPER__COUNT };
extern const uam_helper_table spu_helpers;   /* spu_system.c */

/* A helper's argument: the instruction, decoded. */
static inline uint64_t spu_pack(spu_insn i)
{
    return (uint64_t)i.rt | (uint64_t)i.ra << 8 | (uint64_t)i.rb << 16 | (uint64_t)i.rc << 24
         | (uint64_t)i.op << 32 | (uint64_t)((uint32_t)i.imm & 0xFFFF) << 48;
}
static inline spu_insn spu_unpack(uint64_t v)
{
    return (spu_insn){ .op = (spu_op)(v >> 32 & 0xFF), .rt = (uint8_t)v, .ra = (uint8_t)(v >> 8),
                       .rb = (uint8_t)(v >> 16), .rc = (uint8_t)(v >> 24), .imm = (int16_t)(v >> 48) };
}

/* A register's value in a helper: doubleword 0 the left one, bytes 0-7. */
typedef struct spu_quad { uint64_t d[2]; } spu_quad;

static inline spu_quad spu_quad_get(const uam_cpu *cpu, unsigned n)
{
    return (spu_quad){ { uam_cpu_reg_read(cpu, SPU_R_HI(n), 64), uam_cpu_reg_read(cpu, SPU_R_LO(n), 64) } };
}
static inline void spu_quad_put(uam_cpu *cpu, unsigned n, spu_quad v)
{
    uam_cpu_reg_write(cpu, SPU_R_HI(n), 64, v.d[0]);
    uam_cpu_reg_write(cpu, SPU_R_LO(n), 64, v.d[1]);
}

/* spu_ops.c: the integer instructions the lifter has no IR for */
uint64_t spu_helper_data(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);
/* spu_fp.c: the single-precision instructions, and the double-precision ones with the
 * conversions between the two, with their flags in the FPSCR */
uint64_t spu_helper_fp(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);
uint64_t spu_helper_fp64(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);

#endif /* UAM_SPU_INTERNAL_H */
