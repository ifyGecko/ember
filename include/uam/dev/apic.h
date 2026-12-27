/*
 * uam/dev/apic.h - x86 local APIC (xAPIC register interface) and I/O APIC.
 *
 * Local APIC: one per processor, a 4 KiB register page (PC: 0xFEE00000,
 * relocatable through IA32_APIC_BASE) or, in x2APIC mode, the MSRs
 * 0x800-0x8FF (uam_lapic_x2apic_msrs; IA32_TSC_DEADLINE is
 * uam_lapic_tsc_deadline_msr), register views the board maps in its
 * processor's "msr" space.
 * It owns the processor's INTR and NMI inputs:
 *   - its INTR line goes high while an accepted interrupt outranks the
 *     processor priority, or while LINT0 passes an 8259 request through
 *     (ExtINT, or the APIC disabled); its port "inta" is the acknowledge;
 *   - its NMI line pulses for NMI deliveries and LINT1;
 *   - the LVT timer counts at `bus_hz` (before the divide register), or in
 *     TSC-deadline mode fires when the processor's TSC reaches
 *     IA32_TSC_DEADLINE (the processor's value, from its port "tsc"; the mode
 *     exists only with that port joined).
 *
 * I/O APIC: 24 redirection entries behind an index/data window (PC:
 * 0xFEC00000, 0x20 bytes plus the EOI register at 0x40). Input lines are
 * signal sinks; entries deliver interrupt messages to a local APIC.
 *
 * Line ends (uam/wire.h): a local APIC's outputs "intr", "nmi", "smi" and "init" (to its
 * processor's inputs of those names) and inputs "lint0" and "lint1" (its LINT pins); an
 * I/O APIC's inputs "in0" .. "in23" (its pins).
 *
 * Port ends (uam/port.h). A local APIC offers "inta" (irq-ack: the acknowledge, for its
 * processor's "inta") and needs "extint" (irq-ack: the 8259's acknowledge, for ExtINT and
 * pass-through), "eoi" (notify: the EOI of a level-triggered vector, with the vector, for
 * the I/O APIC's "eoi"), "startup" (notify: a startup IPI, with the vector, for its
 * processor's "sipi") and "tsc" (value: its processor's TSC, its "tsc"). An I/O APIC
 * offers "eoi", which any number of local APICs join, and needs "msg" (apic-msg: where
 * its entries' messages go). A local APIC also offers "msg" and "msi" (pci-msi), which
 * take every message as its own, for a board of one processor without a bus. Open ends
 * do nothing (an open
 * "inta" asks nobody, an open "tsc" is virtual time with no TSC-deadline mode).
 *
 * Messages between them go through ports of the type "apic-msg" below, so a
 * board can put a chipset model in between (SMI delivery, MSI).
 *
 * APIC bus (several processors): the interconnect of the local APICs. It
 * routes interprocessor interrupts (ICR: physical and logical flat/cluster
 * destinations, broadcast and the shorthands; fixed, lowest priority -
 * the first matching APIC -, NMI, SMI, INIT and startup), I/O APIC
 * messages (its offer "msg", for the I/O APIC's "msg") and MSI writes (its
 * offer "msi", of the type "pci-msi" in uam/dev/pci.h, for the PCI bus's
 * "msi"). Each local APIC drives its
 * processor's INIT# input (its end "init") and hands startup IPIs to its port
 * "startup". Without a bus, a local APIC takes every message itself (one
 * processor).
 */
#ifndef UAM_DEV_APIC_H
#define UAM_DEV_APIC_H

#include "uam/device.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/signal.h"

#define UAM_LAPIC_SIZE   0x1000u
#define UAM_IOAPIC_SIZE  0x100u
#define UAM_IOAPIC_PINS  24u

/* Delivery modes (ICR / redirection entry bits 8-10). */
enum uam_apic_mode {
    UAM_APIC_FIXED = 0, UAM_APIC_LOWEST = 1, UAM_APIC_SMI = 2, UAM_APIC_NMI = 4,
    UAM_APIC_INIT = 5, UAM_APIC_SIPI = 6, UAM_APIC_EXTINT = 7,
};

/* "apic-msg": an interrupt message - vector, delivery mode, level-triggered,
 * destination; any number of senders may join one offer. */
extern const uam_port_type uam_apic_port_msg;

typedef struct uam_apic_port_msg_ops {
    void (*deliver)(void *ctx, uint8_t vector, unsigned mode, bool level, uint8_t dest,
                    bool logical);
} uam_apic_port_msg_ops;

typedef struct uam_apic_port_msg_ref { uam_port_ref ref; } uam_apic_port_msg_ref;

static inline void uam_apic_offer_msg(uam_brick *b, const char *name,
                                      const uam_apic_port_msg_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_apic_port_msg, ops, ctx);
}
static inline void uam_apic_need_msg(uam_brick *b, const char *name, uam_apic_port_msg_ref *r,
                                     unsigned flags)
{
    uam_port_need(b, name, &uam_apic_port_msg, &r->ref, flags);
}
static inline void uam_apic_call_msg(const uam_apic_port_msg_ref *r, uint8_t vector,
                                     unsigned mode, bool level, uint8_t dest, bool logical)
{
    ((const uam_apic_port_msg_ops *)r->ref.ops)->deliver(r->ref.ctx, vector, mode, level, dest,
                                                         logical);
}

/* ---- local APIC ---- */
/* A local APIC in m, its timer on its clock (m's unless the board sets another) at that
 * clock's rate (uam_clock_hz), counting at bus_hz; NULL with the reason logged. */
uam_device *uam_lapic_create(uam_machine *m, const char *name, uint64_t bus_hz,
                             uint8_t apic_id);
/* An interrupt-message write (MSI, the offers "msi"): address 0xFEExxxxx with the
 * destination in bits 12-19 and logical mode in bit 2; data holds the vector (0-7),
 * delivery mode (8-10) and trigger mode (15). Other addresses are ignored. */
/* IA32_APIC_BASE changed: the board moves/enables the register page; this
 * tells the APIC whether it is globally enabled. */
void        uam_lapic_set_enabled(uam_device *dev, bool enabled);
/* IA32_APIC_BASE.EXTD: x2APIC mode (the board also stops decoding the
 * register page). The x2APIC ID is the APIC's ID, zero-extended. */
void        uam_lapic_set_x2apic(uam_device *dev, bool on);
/* The APIC's MSRs, as register views (stateless devices, not placed) a board
 * maps in its processor's "msr" register space (uam_hart_reg_space(hart,
 * "msr"), where MSR n is the 8 bytes at 8 * n):
 *   uam_lapic_x2apic_msrs       the x2APIC registers, MSR 0x800 + offset/16:
 *                               UAM_LAPIC_X2APIC_MSRS registers at
 *                               8 * UAM_LAPIC_X2APIC_MSR. Outside x2APIC mode it
 *                               declines (UAM_ERR_INVALID: the processor's
 *                               MSR policy).
 *   uam_lapic_tsc_deadline_msr  IA32_TSC_DEADLINE, one register at
 *                               8 * UAM_LAPIC_TSC_DEADLINE_MSR.
 * The processor faults these MSRs itself when the mode or the feature is off. */
#define UAM_LAPIC_X2APIC_MSR       0x800u
#define UAM_LAPIC_X2APIC_MSRS      0x100u
#define UAM_LAPIC_TSC_DEADLINE_MSR 0x6E0u
uam_device *uam_lapic_x2apic_msrs(uam_device *dev);
uam_device *uam_lapic_tsc_deadline_msr(uam_device *dev);

/* ---- APIC bus ---- */
typedef struct uam_apic_bus uam_apic_bus;
/* A stateless device of m, placed like any other (NULL with the reason logged). */
uam_apic_bus *uam_apic_bus_create(uam_machine *m, const char *name);
uam_device   *uam_apic_bus_device(uam_apic_bus *bus);
uam_status    uam_apic_bus_add(uam_apic_bus *bus, uam_device *lapic);

/*
 * The local APIC register page as every processor sees it at one address, a device of m:
 * an access goes to the APIC of the hart that makes it (the master of its record,
 * uam_device_access: the hart's index into `lapics`, which is copied); one no hart makes
 * goes to the first. An APIC in x2APIC mode or disabled (uam_lapic_set_x2apic,
 * uam_lapic_set_enabled) has no window: its hart's access is served as one no region
 * decodes (UAM_ERR_UNCLAIMED, uam/device.h), as a board disables a lone APIC's page. Map
 * this instead of a single APIC on a multiprocessor board.
 */
uam_device   *uam_lapic_window_create(uam_machine *m, const char *name,
                                      uam_device *const *lapics, unsigned n);

/* ---- I/O APIC ---- */
/* An I/O APIC in m (NULL with the reason logged). */
uam_device *uam_ioapic_create(uam_machine *m, const char *name, uint8_t id);

#endif /* UAM_DEV_APIC_H */
