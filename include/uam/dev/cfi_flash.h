/*
 * uam/dev/cfi_flash.h - NOR flash with the Intel/Sharp command set (CFI
 * "command set 0001"), byte-wide, mapped as a ROM device: the array executes
 * in place and reads at memory speed while in read-array mode; the command
 * interface switches it to status, identifier and CFI query modes.
 *
 * Commands: 0xFF read array, 0x70 read status, 0x50 clear status, 0x90 read
 * identifier, 0x98 CFI query, 0x40/0x10 program byte, 0x20/0xD0 block erase,
 * 0x60/0x01 and 0x60/0xD0 block lock/unlock (accepted, not enforced). Program
 * and erase complete at once; the status register then reads 0x80 (ready), or
 * with an error bit if the operation was refused.
 *
 * Port ends (uam/port.h): needs "write-gate", of the type "cfi-gate" below: every
 * program and erase first asks its peer `allowed(ctx, offset)`; a refusal fails the
 * operation with a status error, as a protected part does. Chipset models offer it for
 * their own rules (writes only in SMM, only with a BIOS-write-enable bit set, protected
 * ranges). Left open, every write is allowed.
 */
#ifndef UAM_DEV_CFI_FLASH_H
#define UAM_DEV_CFI_FLASH_H

#include "uam/blockdev.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/space.h"

extern const uam_port_type uam_cfi_flash_port_gate;

typedef struct uam_cfi_flash_port_gate_ops {
    bool (*allowed)(void *ctx, uint64_t off);
} uam_cfi_flash_port_gate_ops;

typedef struct uam_cfi_flash_port_gate_ref { uam_port_ref ref; } uam_cfi_flash_port_gate_ref;

static inline void uam_cfi_flash_offer_gate(uam_brick *b, const char *name,
                                            const uam_cfi_flash_port_gate_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_cfi_flash_port_gate, ops, ctx);
}
static inline void uam_cfi_flash_need_gate(uam_brick *b, const char *name,
                                           uam_cfi_flash_port_gate_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_cfi_flash_port_gate, &r->ref, flags);
}
static inline bool uam_cfi_flash_call_gate(const uam_cfi_flash_port_gate_ref *r, uint64_t off)
{
    return ((const uam_cfi_flash_port_gate_ops *)r->ref.ops)->allowed(r->ref.ctx, off);
}

/* Create the device in m and map it in `space` (a ROMD region named as the device,
 * uam_space_map_romd) at [base, base+size) with `data` as contents, the rest erased (0xFF).
 * `block_size` is the erase block (a power of two dividing size). NULL with the reason
 * logged; a flash that cannot be mapped stays in m, unmapped. uam_cfi_flash_region: the
 * array's region, from sealing on (NULL before). */
uam_device *uam_cfi_flash_create(uam_machine *m, const char *name, uam_space *space,
                                 uint64_t base, uint64_t size, uint64_t block_size,
                                 const void *data, size_t len);
uam_region *uam_cfi_flash_region(uam_device *dev);
/* Write-protect the whole array (programs and erases fail with a status error). */
void        uam_cfi_flash_set_protected(uam_device *dev, bool on);
/*
 * The store of the flash's image (blockdev.h), which the board opens and hands over before
 * sealing: the array holds what the store does from sealing on, over what `data` gave it. A
 * store that writes through (UAM_BLK_WRITE_THROUGH) is kept in step with the array: each
 * program and erase writes the sectors it touched, at once, so the contents persist across
 * runs. Any other store is only read: the array is the machine's memory, in every snapshot,
 * and the host file never changes. The device takes the store (uam_backend_take), which notes
 * the machine for one that writes through: fuzzing it, recording it and replaying it are
 * refused.
 * UAM_ERR_SEALED: the world is sealed. UAM_ERR_INVALID: no store, one of another world, one a
 * device took already, a second one, one larger than the flash; one that writes through whose
 * image is no whole number of sectors (`cut`) or does not cover the flash, since part of the
 * array would then reach no file. Else what reading it gave. Each logged. A store only read
 * may be shorter; what it leaves out of its image is warned of.
 */
uam_status  uam_cfi_flash_set_store(uam_device *dev, uam_blockdev *bd);
/* The manufacturer and device codes the read-identifier command returns
 * (default 0 and 0: the part names no vendor). */
void        uam_cfi_flash_set_ids(uam_device *dev, uint8_t manufacturer, uint8_t device);

#endif /* UAM_DEV_CFI_FLASH_H */
