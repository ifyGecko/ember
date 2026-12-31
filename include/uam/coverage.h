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
/*
 * Groups of harts (cov.h), as a fuzzer tells them apart: by ISA, harts of one ISA are one; by
 * hart, each is one (harts of one ISA that run different programs in stores of their own);
 * shared, all are one. uam_cov_groups numbers the harts of m into group[0..n - 1] (n:
 * uam_machine_nharts) from 0 in the order placed, the group of `first` (NULL: the machine's
 * first hart) before the others, and returns how many there are. An ISA is what the hart was
 * made with: a byte order or a model makes no group of its own.
 */
typedef enum uam_group_by {
    UAM_GROUP_BY_ISA,
    UAM_GROUP_BY_HART,
    UAM_GROUP_BY_SHARED,
} uam_group_by;
unsigned        uam_cov_groups(uam_machine *m, uam_group_by by, const uam_hart *first,
                               unsigned *group);
/* The group of each hart of the machine, by index (copied): harts of two groups count one pc in
 * different buckets, and group 0's buckets are those of an instrument without groups.
 * Translated code of the harts whose group changes is discarded; what they counted before
 * stays where it is, so set the groups before the first run. UAM_ERR_INVALID for an
 * instrument that is not coverage. */
uam_status      uam_coverage_set_groups(uam_instrument *cov, const unsigned *group);

/* Hart i's coverage state under `cov`; NULL when cov does not cover hart i (or is not a
 * coverage instrument). */
uam_cov_state  *uam_coverage_state(const uam_instrument *cov, unsigned i);

#endif /* UAM_COVERAGE_H */
