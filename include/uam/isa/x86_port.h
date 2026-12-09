/*
 * uam/isa/x86_port.h - The port types of the x86-64 hart (uam/port.h), for the devices
 * that serve them: a device file may include this header, not uam/isa/x86.h.
 *
 * "x86-cpuid": the platform's changes to CPUID. The hart needs it as "cpuid" and calls it
 * after it has computed its own answer r[0..3] (EAX, EBX, ECX, EDX) for (leaf, subleaf);
 * the peer may change any of it: what the module does not describe itself
 * (vendor-specific leaves, an extended signature in 0x80000001, topology, cache
 * descriptors) or a raised maximum leaf. Left open, the module's answer stands.
 */
#ifndef UAM_ISA_X86_PORT_H
#define UAM_ISA_X86_PORT_H

#include "uam/port.h"

extern const uam_port_type uam_x86_port_cpuid;

typedef struct uam_x86_port_cpuid_ops {
    void (*cpuid)(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t r[4]);
} uam_x86_port_cpuid_ops;

typedef struct uam_x86_port_cpuid_ref { uam_port_ref ref; } uam_x86_port_cpuid_ref;

static inline void uam_x86_offer_cpuid(uam_brick *b, const char *name,
                                       const uam_x86_port_cpuid_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_x86_port_cpuid, ops, ctx);
}
static inline void uam_x86_need_cpuid(uam_brick *b, const char *name,
                                      uam_x86_port_cpuid_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_x86_port_cpuid, &r->ref, flags);
}
static inline void uam_x86_call_cpuid(const uam_x86_port_cpuid_ref *r, uint32_t leaf,
                                      uint32_t subleaf, uint32_t out[4])
{
    ((const uam_x86_port_cpuid_ops *)r->ref.ops)->cpuid(r->ref.ctx, leaf, subleaf, out);
}

#endif /* UAM_ISA_X86_PORT_H */
