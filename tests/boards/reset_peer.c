/*
 * reset_peer.c - A test device that resets another machine of its world (reset_peer.h).
 */
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/state.h"
#include "uam/machine_core.h"   /* the peer's run state: whether it is in a run */

#include "reset_peer.h"

struct reset_peer {
    uam_device   dev;
    uam_machine *peer;
    uam_clock   *clock;
    uam_timer    t;
    uint64_t     entry, period;
    bool         try;
    unsigned     tried, refused;   /* the host's counts, not state */
};

static void rp_fire(void *ctx)
{
    reset_peer *d = ctx;
    if (d->peer->run.in_run) {
        d->tried++;
        if (d->try && uam_machine_reset(d->peer, d->entry) == UAM_ERR_INVALID)
            d->refused++;
    }
    uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void rp_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    reset_peer *d = UAM_CONTAINER_OF(uam_device_of(b), reset_peer, dev);
    uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void rp_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_timer(w, &UAM_CONTAINER_OF(uam_device_of(b), reset_peer, dev)->t);
}

static void rp_restore(uam_brick *b, uam_state_reader *r)
{
    uam_state_get_timer(r, &UAM_CONTAINER_OF(uam_device_of(b), reset_peer, dev)->t);
}

static void rp_destroy(uam_brick *b)
{
    reset_peer *d = UAM_CONTAINER_OF(uam_device_of(b), reset_peer, dev);
    uam_clock_cancel(d->clock, &d->t);
}

static uam_status rp_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)dev, (void)off, (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status rp_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev, (void)off, (void)size, (void)val;
    return UAM_OK;
}

static const uam_device_ops rp_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-reset-peer", .reset = rp_reset,
               .save = rp_save, .restore = rp_restore, .destroy = rp_destroy },
    .read = rp_read, .write = rp_write,
};

reset_peer *reset_peer_new(uam_machine *m, const char *name, uam_machine *peer, uint64_t entry,
                           uint64_t period, bool try)
{
    reset_peer *d = uam_device_new(m, name, sizeof(*d), &rp_ops);
    if (!d)
        return NULL;
    d->peer = peer;
    d->clock = uam_machine_clock(m);
    d->entry = entry;
    d->period = period;
    d->try = try;
    uam_timer_init(&d->t, rp_fire, d);
    return d;
}

unsigned reset_peer_tried(const reset_peer *d) { return d->tried; }
unsigned reset_peer_refused(const reset_peer *d) { return d->refused; }
