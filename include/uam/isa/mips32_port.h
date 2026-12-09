/*
 * uam/isa/mips32_port.h - The port types of the MIPS32 hart (uam/port.h), for the devices
 * that call them: a device file may include this header, not uam/isa/mips32.h.
 *
 * "mips-eic": an external interrupt controller's request (Config3.VEIC). The controller
 * presents its highest request whenever it changes: the requested interrupt priority
 * level (RIPL, 0 = none), the vector number, an explicit vector offset from EBase (or
 * UAM_MIPS_EIC_NO_OFFSET: 0x200 + vector * the IntCtl.VS spacing) and the shadow set to
 * use. The hart offers it as "eic"; the controller needs it.
 */
#ifndef UAM_ISA_MIPS32_PORT_H
#define UAM_ISA_MIPS32_PORT_H

#include "uam/port.h"

#define UAM_MIPS_EIC_NO_OFFSET 0xFFFFFFFFu

extern const uam_port_type uam_mips_port_eic;

typedef struct uam_mips_port_eic_ops {
    void (*request)(void *ctx, unsigned ripl, unsigned vector, uint32_t offset,
                    unsigned shadow_set);
} uam_mips_port_eic_ops;

typedef struct uam_mips_port_eic_ref { uam_port_ref ref; } uam_mips_port_eic_ref;

static inline void uam_mips_offer_eic(uam_brick *b, const char *name,
                                      const uam_mips_port_eic_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_mips_port_eic, ops, ctx);
}
static inline void uam_mips_need_eic(uam_brick *b, const char *name, uam_mips_port_eic_ref *r,
                                     unsigned flags)
{
    uam_port_need(b, name, &uam_mips_port_eic, &r->ref, flags);
}
static inline void uam_mips_call_eic(const uam_mips_port_eic_ref *r, unsigned ripl,
                                     unsigned vector, uint32_t offset, unsigned shadow_set)
{
    ((const uam_mips_port_eic_ops *)r->ref.ops)->request(r->ref.ctx, ripl, vector, offset,
                                                          shadow_set);
}

#endif /* UAM_ISA_MIPS32_PORT_H */
