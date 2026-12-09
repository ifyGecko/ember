/*
 * test_machine.h - A machine for a unit test.
 *
 * tm_new makes a world of one machine, "main", with one hart of the given ISA, and
 * returns the machine (NULL if that fails, with the reason logged); tm_new_order does so
 * with the hart big-endian or not (an ISA whose order is chosen or switchable); tm_free frees its
 * world (NULL: nothing). Unit tests are tests of the core: they include the core's
 * headers (machine_core.h) and may reach inside a processor, an executor, the bus or the
 * scheduler, through the core's accessors (uam_machine_cpu, uam_machine_exec,
 * uam_machine_bus, uam_machine_sched), never through a machine's fields. tm_seal seals
 * the machine's world (uam_world_seal) once the test has placed and joined what it
 * places: joins carried out, seal ops run, the machine reset at its reset pc (unless it
 * was reset before). It returns the machine, or NULL if sealing failed.
 *
 * A test goes: tm_new, place and join (devices with uam_space_map_device, their line ends
 * with uam_wire, CPU models set), then seal, then run. RAM and ROM may be mapped at any time. Most tests
 * start their code at an entry of their own: tm_seal_at(m, entry) makes entry the reset
 * pc and seals, so that the machine's first reset, sealing's, is at entry; a test resets
 * again (uam_machine_reset) only where it did before, to start over. tm_sealed seals at
 * the reset pc the machine has: a machine that only holds devices a test maps on a bus of
 * its own is sealed with it once they are placed, before the test drives them. With either,
 * a machine that does not seal ends the test there (exit status 1, the reason logged).
 *
 * tm_out is the signal of a brick's output end (NULL: no such output). tm_receiver places
 * a device `name` with no registers and no state whose inputs "in0" .. "in<n-1>" call
 * sink(ctx, k, level): the far end of a wire from a line a test watches.
 */
#ifndef TEST_MACHINE_H
#define TEST_MACHINE_H

#include <stdio.h>
#include <stdlib.h>

#include "uam/device.h"
#include "uam/machine_core.h"

static inline uam_machine *tm_new(const uam_isa *isa)
{
    uam_world *w = uam_world_new();
    uam_machine *m = w ? uam_machine_new(w, "main") : NULL;
    if (!m || !uam_machine_add_hart(m, "hart0", isa)) {
        uam_world_free(w);
        m = NULL;
    }
    return m;
}

static inline uam_machine *tm_new_order(const uam_isa *isa, bool big)
{
    uam_machine *m = tm_new(isa);
    if (m && uam_hart_set_big_endian(uam_machine_hart(m, 0), big) != UAM_OK) {
        uam_world_free(uam_machine_world(m));
        m = NULL;
    }
    return m;
}

static inline void tm_free(uam_machine *m)
{
    if (m)
        uam_world_free(uam_machine_world(m));
}

static inline uam_machine *tm_seal(uam_machine *m)
{
    return m && uam_world_seal(uam_machine_world(m)) == UAM_OK ? m : NULL;
}

static inline uam_machine *tm_sealed(uam_machine *m)
{
    if (!tm_seal(m)) {
        fprintf(stderr, "FAIL: sealing the test's machine\n");
        exit(1);
    }
    return m;
}

static inline uam_machine *tm_seal_at(uam_machine *m, uint64_t entry)
{
    if (m)
        uam_machine_set_reset_pc(m, entry);
    return tm_sealed(m);
}

static inline uam_signal *tm_out(uam_brick *b, const char *name)
{
    uam_line *l = b ? uam_line_of(b, name) : NULL;
    return l && uam_line_is_out(l) ? l->signal : NULL;
}

static const uam_device_ops tm_receiver_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-receiver", .flags = UAM_BRICK_STATELESS },
};

static inline uam_brick *tm_receiver(uam_machine *m, const char *name, uam_signal_sink sink,
                                     void *ctx, unsigned n)
{
    uam_device *d = uam_device_new(m, name, sizeof(*d), &tm_receiver_ops);
    if (!d)
        return NULL;
    uam_line_ins(&d->brick, "in", sink, ctx, 0, n);
    return &d->brick;
}

#endif /* TEST_MACHINE_H */
