/*
 * vop.h - The V profile's operations in C (docs/uam-isa.md section 7.9): one function per
 * operation and lane width, the definition the interpreter runs and every backend without
 * an emission of its own calls. Internal to the core.
 */
#ifndef UAM_EXEC_VOP_H
#define UAM_EXEC_VOP_H

#include "uam/ir.h"

/* Computes slot d from the slots a, b and c (16 bytes each in the register file, a
 * little-endian integer; those the operation has no use for are not read) and the
 * immediate, and returns the summary (UAM_V_SATURATED or UAM_V_ALL, UAM_V_NONE; 0 of an
 * operation without one). The sources are read before d is written, so d may be any of
 * them. Nothing else is read or written, and nothing fails. */
typedef uint32_t (*uam_vop_fn)(uint8_t *d, const uint8_t *a, const uint8_t *b, const uint8_t *c,
                               uint32_t imm);

typedef struct uam_vop_entry {
    uam_vop_fn  fn;     /* NULL: the operation has no such lane width */
    const char *name;   /* for --jit-code */
} uam_vop_entry;

/* By operation and lane width, 8 << the second index. */
extern const uam_vop_entry uam_vop_entries[UAM_V__COUNT][4];

static inline const uam_vop_entry *uam_vop_entry_of(const uam_insn *in)
{
    return &uam_vop_entries[uam_vop_kind(in)][in->width == 8 ? 0 : in->width == 16 ? 1 : in->width == 32 ? 2 : 3];
}

#endif /* UAM_EXEC_VOP_H */
