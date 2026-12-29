/*
 * uam/dev/gfx_capture.h - The capture of a 3D device's calls (uam/gfx_stream.h), joined to a stream
 * of the world (uam/gfx_sink.h).
 *
 * What the device does besides, each one line:
 *
 *     when the guest shows a surface     uam_gfx_capture_present(gfx, &surface, uam_device_now(dev));
 *     in its restore op                  uam_gfx_capture_resync(gfx);
 *
 * Its destroy op ends the stream with uam_gfx_destroy.
 *
 * Dependencies: gfx_stream.h, gfx_sink.h, device.h, space.h.
 */
#ifndef UAM_DEV_GFX_CAPTURE_H
#define UAM_DEV_GFX_CAPTURE_H

#include "uam/device.h"
#include "uam/gfx_sink.h"
#include "uam/gfx_stream.h"
#include "uam/space.h"

/* Write g's calls to `sink`, which dev takes (uam_backend_take). `space` is what g's callbacks
 * reach: the capture reads it with uam_space_peek_bytes, so no DMA observer, watch or trace sees more
 * than without it. UAM_ERR_INVALID, logged: the sink is taken, or g has a capture. */
uam_status uam_gfx_capture_to(uam_gfx *g, uam_device *dev, uam_space *space, uam_gfx_sink *sink);

#endif /* UAM_DEV_GFX_CAPTURE_H */
