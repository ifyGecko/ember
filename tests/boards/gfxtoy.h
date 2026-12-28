/*
 * gfxtoy.h - gfxtoy, a 3D device for ember's own tests (gfxtoy.c): the smallest front end of the
 * 3D library (uam/gfx.h) a guest can program. It is ember's own invention and like no real part;
 * its registers (gfxtoy_regs.h) hold the library's own numbers and its programs are the library's
 * instructions, so that there is nothing to translate. rv32-gfx-test (gfx_test.c) has one.
 *
 * A guest describes a target, a vertex stream and a texture, loads two programs, sets constants,
 * and gives commands: CLEAR, DRAW, PRESENT, LOAD_VERTEX, LOAD_FRAGMENT. The viewport is the whole
 * target with y up, depth runs from 0 to 1 with z of 0 to w.
 *
 * Time. A command does its work at the access that gives it, on the registers as they are then,
 * and is BUSY for a time that depends on the work alone, in ticks of the device's clock: 50 and one
 * an instruction (LOAD), 100 and one for 16 pixels of the target (CLEAR), 100 and 4 a vertex and
 * one for 4 pixels drawn (DRAW), 10 (PRESENT). Then DONE is set, with ERROR where something was
 * wrong. A model of time, not a measurement. A command given while BUSY is refused.
 *
 * Interrupt: the line "irq" is up while STATUS and ENABLE share DONE or ERROR.
 *
 * Snapshots hold the registers, the programs as they were loaded, what is shown, and the timer.
 *
 * With a `sink` (uam/gfx_sink.h) its calls are written there; PRESENT is a frame of that stream.
 * `only`: it draws nothing itself (uam_gfx_set_capture_only); a brick of another type.
 */
#ifndef UAM_TEST_GFXTOY_H
#define UAM_TEST_GFXTOY_H

#include "uam/gfx.h"
#include "uam/gfx_sink.h"
#include "uam/machine.h"

#include "gfxtoy_regs.h"

/* The device, placed in m as `name` (not mapped: the caller maps it, GFXTOY_SIZE bytes). It
 * reaches memory through `space` (NULL: m's first); sink: NULL, none. NULL, logged. */
uam_device *test_gfxtoy_create(uam_machine *m, const char *name, uam_space *space,
                               uam_gfx_sink *sink, bool only);
/* What it shows, for a presenter (uam_scanout_fn, uam/dev/scanout.h): ctx is the device. */
bool        test_gfxtoy_shown(void *ctx, uam_gfx_surface *s);

#endif /* UAM_TEST_GFXTOY_H */
