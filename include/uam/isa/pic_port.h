/*
 * uam/isa/pic_port.h - The port types of the PIC hart (uam/port.h), for the devices that
 * serve them: a device file may include this header, not uam/isa/pic.h.
 *
 * "pic-tblwt": PIC18 table writes. TBLWT hands the flash controller that offers it
 * TBLPTR and TABLAT. The hart needs it as "tblwt"; left open, TBLWT does nothing.
 */
#ifndef UAM_ISA_PIC_PORT_H
#define UAM_ISA_PIC_PORT_H

#include "uam/port.h"

extern const uam_port_type uam_pic_port_tblwt;

typedef struct uam_pic_port_tblwt_ops {
    void (*write)(void *ctx, uint32_t addr, uint8_t byte);
} uam_pic_port_tblwt_ops;

typedef struct uam_pic_port_tblwt_ref { uam_port_ref ref; } uam_pic_port_tblwt_ref;

static inline void uam_pic_offer_tblwt(uam_brick *b, const char *name,
                                       const uam_pic_port_tblwt_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_pic_port_tblwt, ops, ctx);
}
static inline void uam_pic_need_tblwt(uam_brick *b, const char *name,
                                      uam_pic_port_tblwt_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_pic_port_tblwt, &r->ref, flags);
}
static inline void uam_pic_call_tblwt(const uam_pic_port_tblwt_ref *r, uint32_t addr,
                                      uint8_t byte)
{
    ((const uam_pic_port_tblwt_ops *)r->ref.ops)->write(r->ref.ctx, addr, byte);
}

#endif /* UAM_ISA_PIC_PORT_H */
