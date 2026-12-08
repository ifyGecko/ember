/*
 * reg_stride.h - byte registers spaced 1 << shift bytes apart (see reg_stride.c).
 */
#ifndef REG_STRIDE_H
#define REG_STRIDE_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"

/* The adapter, created in m, in front of `inner` (a device of m, created first). shift >= 2
 * (byte-spaced registers need no adapter). NULL with the reason logged. Map the adapter, not
 * the inner device, with the SoC's byte order:
 *   uam_space_map_device_ex(space, name, base, 8 << shift, dev,
 *                           &(uam_map_attrs){ .endian = UAM_ACC_BE }); */
uam_device *reg_stride_create(uam_machine *m, const char *name, uam_device *inner, unsigned shift);

#endif
