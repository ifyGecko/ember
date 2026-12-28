/*
 * uam/dev/scanout.h - A presenter for any display that is a surface in memory: it shows what a
 * device scans out, a surface as uam/gfx.h describes one, as frames of a video stream (video.h).
 *
 * The device, or the board, says what is shown now by a callback:
 *
 *     static bool shown(void *ctx, uam_gfx_surface *s)
 *     {
 *         const my_display *d = ctx;
 *         *s = (uam_gfx_surface){ .addr = d->front, .pitch = d->pitch, .w = d->w, .h = d->h,
 *                                 .format = UAM_GFX_R5G6B5, .endian = UAM_ACC_LE };
 *         return d->on;
 *     }
 *     ...
 *     uam_scanout_presenter_create(m, NULL, NULL, shown, d, video, hz / 60);
 *
 * The device need not draw with the 3D library: a plain frame buffer is such a surface too.
 *
 * Dependencies: gfx.h, instrument.h, space.h, video.h.
 */
#ifndef UAM_DEV_SCANOUT_H
#define UAM_DEV_SCANOUT_H

#include "uam/gfx.h"
#include "uam/instrument.h"
#include "uam/space.h"
#include "uam/video.h"

/* The largest width and height presented. */
#define UAM_SCANOUT_MAX_DIM 4096u

/* The surface shown now into *s: any colour surface a draw can go to, in any layout. false:
 * nothing is shown (no frame). Called while no hart runs; it changes nothing of the guest and
 * nothing the guest can see. */
typedef bool (*uam_scanout_fn)(void *ctx, uam_gfx_surface *s);

/*
 * An observing instrument of m (type "scanout-presenter"; NULL name: that) that asks `shown`
 * every `period` ticks of m's root clock, reads the surface from `space` (NULL: m's first) and
 * presents it to `video` (it takes the stream, uam_backend_take), stamped with its tick.
 *
 * It runs on a passive timer (clock.h), as the VGA presenter (dev/vga.h) does and with its
 * promises: the guest's run is the same with it as without, and the frames are a function of the
 * run, cut anywhere, restored and on threads. It draws nothing and reads with a library context
 * of its own, as a debugger reads: no DMA observer, watch or device sees it, and it counts in
 * nothing. It is in no snapshot. Removed with uam_instrument_remove, or with its machine; `ctx` must live as long.
 *
 * Memory only: RAM and ROM of the space, directly or through an alias. Pixels elsewhere (a
 * device's registers, a window to another machine, nothing) are black. An alias is not looked
 * behind: a board shows no surface through one of a device's region. A surface that is not one uam_gfx_read takes as a colour, or
 * one larger than UAM_SCANOUT_MAX_DIM, presents no frame (uam_scanout_presenter_skipped).
 *
 * NULL, with the reason logged: no machine, a space of another, no callback, no stream or one
 * another brick has taken, a period of 0, the name taken, out of memory.
 */
uam_instrument *uam_scanout_presenter_create(uam_machine *m, const char *name, uam_space *space,
                                             uam_scanout_fn shown, void *ctx, uam_video *video,
                                             uint64_t period);
/* Times it had nothing it could present (above); 0 if i is not a scan-out presenter. */
uint64_t        uam_scanout_presenter_skipped(const uam_instrument *i);

#endif /* UAM_DEV_SCANOUT_H */
