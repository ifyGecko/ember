/*
 * uam/coverage.h - Edge coverage as an instrument on a hart or on the whole machine.
 *
 * A coverage instrument (type "coverage", observing) puts the coverage pass (cov.h) on
 * every hart it covers - the one hart it is placed on, or every hart of the machine -
 * and counts into the caller's map (uam_cov_state, cpu.h). The first hart it
 * covers counts in the caller's state; every other one in a copy the instrument keeps
 * (same map and history shape, its own history), so an edge never joins two harts'
 * paths and the map does not depend on where slices end beyond what the guest itself
 * does. uam_coverage_state gives each hart's state: reset each one's history
 * (uam_cov_reset_prev) where the caller's would be reset.
 *
 * Placed at any time, sealed or not; a hart has at most one coverage instrument, and
 * the machine places no hart once one covers the machine or one of its harts.
 * uam_instrument_remove turns coverage off on the harts it covered. It changes nothing
 * a snapshot holds.
 *
 * Dependencies: cov.h, cpu.h, instrument.h, machine.h.
 */
#ifndef UAM_COVERAGE_H
#define UAM_COVERAGE_H

#include "uam/cov.h"
#include "uam/cpu.h"
#include "uam/instrument.h"
#include "uam/machine.h"

/*
 * Coverage of the sites given (copied) as the instrument `name`, on `target`: a hart
 * of m, or NULL for every hart of m. NULL with err
 * saying why (or an error line where err is NULL): no site, no state, a state the pass
 * cannot count into, two sites at one pc, a target that is not a hart of m or the
 * machine, a hart that has coverage already, a name taken, out of memory.
 */
uam_instrument *uam_coverage_create(uam_machine *m, const char *name, uam_brick *target,
                                    const uam_cov_site *sites, size_t n,
                                    uam_cov_state *state, char *err, size_t errlen);
/* Block coverage (uam_cov_pass_create_blocks_ex, cov.h; with o->contexts the state's
 * contexts are on, uam_cov_irq_ctx in cpu.h), refused as above with an error line: `o`
 * NULL is the plain block mode (uam_cov_pass_create_blocks). */
uam_instrument *uam_coverage_create_blocks(uam_machine *m, const char *name,
                                           uam_brick *target, uam_cov_state *state,
                                           const uam_cov_block_opts *o);
/* Hart i's coverage state under `cov`; NULL when cov does not cover hart i (or is not a
 * coverage instrument). */
uam_cov_state  *uam_coverage_state(const uam_instrument *cov, unsigned i);

#endif /* UAM_COVERAGE_H */
