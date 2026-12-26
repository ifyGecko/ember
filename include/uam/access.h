/*
 * uam/access.h - Memory access attributes, and the record of an access.
 *
 * Shared vocabulary between the IR (memory-op flags, docs/uam-isa.md section 6.1)
 * and the memory interfaces (space.h, device.h). Kept in its own header so that
 * ir.h and the memory interfaces do not depend on each other.
 *
 * The record of an access says who made it and in what state: a device serving an access
 * asks for it with uam_device_access (device.h), a DMA observer is handed it (space.h).
 * The flags travel as an unsigned: bits 0 to 7 are what a lifter may put on an IR memory
 * op, 8 and 9 the core's own, 10 to 15 the master's state, set on the way to a device
 * only (never on the inline memory path, which reaches no device), 16 a table walk's.
 */
#ifndef UAM_ACCESS_H
#define UAM_ACCESS_H

enum uam_access_attr {
    /* Attributes that may appear on IR memory ops. */
    UAM_ACC_LE      = 1u << 0, /* little-endian byte order */
    UAM_ACC_BE      = 1u << 1, /* big-endian byte order */
    UAM_ACC_ALIGNED = 1u << 2, /* misaligned address faults instead of splitting */
    UAM_ACC_X       = 1u << 3, /* exclusive (load-reserved / store-conditional) */
    UAM_ACC_ACQ     = 1u << 4, /* acquire ordering */
    UAM_ACC_REL     = 1u << 5, /* release ordering */
    UAM_ACC_UNPRIV  = 1u << 6, /* perform at user privilege */
    UAM_ACC_PHYS    = 1u << 7, /* bypass address translation */

    /* Attributes set only by the core, never by lifted code. */
    UAM_ACC_FETCH   = 1u << 8, /* instruction fetch */
    UAM_ACC_DEBUG   = 1u << 9, /* side-effect-free peek/poke (loader, debugger) */
};

/* Attributes a lifter is allowed to place on an IR memory op. */
#define UAM_ACC_IR_MASK 0x00FFu

/* The master's state, in a record's attrs. */
#define UAM_ACC_USER    (1u << 10)   /* the master's least privileged mode */
#define UAM_ACC_SECURE  (1u << 11)   /* the master's secure state */
#define UAM_ACC_BOARD   (0xFu << 12) /* four bits the board defines, for its own masters
                                      * (uam_device_set_access_bits, machine.h) */
#define UAM_ACC_STATE   (UAM_ACC_USER | UAM_ACC_SECURE | UAM_ACC_BOARD)

/* A write a hart's table walk makes, not one of its instructions' (PowerPC's referenced
 * and changed bits in a page table entry): set by an ISA module, never on an IR op. Its
 * master is the hart, as a device sees it, but it stalls nothing (uam_device_stall adds
 * nothing to the hart) and a device must arm no steal from it: a walk is made where a
 * translation is asked, which may be outside any instruction (a block's translation, the
 * spin detector's), where no rule could foresee what it adds (REDESIGN 23.18). */
#define UAM_ACC_WALK    (1u << 16)

typedef struct uam_brick uam_brick;

/* Who made an access, and in what state. */
typedef struct uam_access {
    uam_brick *master;      /* the hart, or the device mastering DMA; NULL: a tool (a
                             * debugger, the loader, a call from outside the machine) */
    unsigned   attrs;       /* the flags the address space was given (UAM_ACC_*), with the
                             * master's state bits */
} uam_access;

#endif /* UAM_ACCESS_H */
