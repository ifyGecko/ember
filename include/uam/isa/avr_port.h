/*
 * uam/isa/avr_port.h - The port types of the AVR hart (uam/port.h), for the devices that
 * serve them: a device file may include this header, not uam/isa/avr.h.
 *
 * "avr-spm": self-programming. SPM hands the flash controller that offers it the Z
 * pointer (a byte address, with RAMPZ) and the word in r1:r0. The hart needs it as "spm";
 * left open, SPM does nothing.
 */
#ifndef UAM_ISA_AVR_PORT_H
#define UAM_ISA_AVR_PORT_H

#include "uam/port.h"

extern const uam_port_type uam_avr_port_spm;

typedef struct uam_avr_port_spm_ops {
    void (*write)(void *ctx, uint32_t addr, uint16_t word);
} uam_avr_port_spm_ops;

typedef struct uam_avr_port_spm_ref { uam_port_ref ref; } uam_avr_port_spm_ref;

static inline void uam_avr_offer_spm(uam_brick *b, const char *name,
                                     const uam_avr_port_spm_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_avr_port_spm, ops, ctx);
}
static inline void uam_avr_need_spm(uam_brick *b, const char *name, uam_avr_port_spm_ref *r,
                                    unsigned flags)
{
    uam_port_need(b, name, &uam_avr_port_spm, &r->ref, flags);
}
static inline void uam_avr_call_spm(const uam_avr_port_spm_ref *r, uint32_t addr, uint16_t word)
{
    ((const uam_avr_port_spm_ops *)r->ref.ops)->write(r->ref.ctx, addr, word);
}

#endif /* UAM_ISA_AVR_PORT_H */
