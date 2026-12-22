/*
 * chardev.c - Character device plumbing shared by all backends (uam/chardev.h).
 *
 * Buffers host input until the frontend can take it. No host I/O here.
 */
#include <string.h>

#include "uam/chardev.h"
#include "uam/machine_core.h"

size_t uam_chardev_write(uam_chardev *cd, const void *buf, size_t len)
{
    if (!cd)
        return len; /* no backend: output is discarded */
    if (cd->taps.live) {
        for (uint32_t i = 0, n = uam_subs_begin(&cd->taps); i < n; i++) {
            uam_sub e;
            if (uam_subs_at(&cd->taps, i, &e))
                ((uam_chardev_tap_fn)e.fn)(e.ctx, buf, len);
        }
        uam_subs_end(&cd->taps);
    }
    return cd->ops->write ? cd->ops->write(cd, buf, len) : len;
}

/* Hand queued input to the frontend, as much as it accepts. */
static void deliver(uam_chardev *cd)
{
    if (!cd->receive || cd->held)
        return;
    while (cd->rx_len) {
        size_t room = cd->can_receive ? cd->can_receive(cd->fe_ctx) : cd->rx_len;
        if (!room)
            return;
        size_t chunk = UAM_CHARDEV_RXBUF - cd->rx_head;   /* contiguous run */
        if (chunk > cd->rx_len)
            chunk = cd->rx_len;
        if (chunk > room)
            chunk = room;
        const uint8_t *p = cd->rx + cd->rx_head;
        cd->rx_head = (cd->rx_head + chunk) % UAM_CHARDEV_RXBUF;
        cd->rx_len -= chunk;
        cd->receive(cd->fe_ctx, p, chunk);
    }
}

void uam_chardev_set_frontend(uam_chardev *cd, size_t (*can_receive)(void *ctx),
                              void (*receive)(void *ctx, const uint8_t *buf, size_t len),
                              void *ctx)
{
    if (!cd)
        return;
    cd->can_receive = can_receive;
    cd->receive = receive;
    cd->fe_ctx = ctx;
    /* A device sets its frontend in its seal op: it takes the chardev. */
    cd->backend.taker = receive ? uam_backend_sealing(&cd->backend) : NULL;
    deliver(cd);
}

void uam_chardev_accept_input(uam_chardev *cd)
{
    if (!cd)
        return;
    /* Backends without a host fd (fixed input) refill right away. */
    if (!cd->ops->fd && cd->ops->poll && cd->rx_len < UAM_CHARDEV_RXBUF
        && uam_gate_reads_(&cd->backend))
        cd->ops->poll(cd);
    deliver(cd);
}

size_t uam_chardev_enter_(uam_chardev *cd, uint64_t time, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t n = 0;
    while (n < len && cd->rx_len < UAM_CHARDEV_RXBUF) {
        cd->rx[(cd->rx_head + cd->rx_len) % UAM_CHARDEV_RXBUF] = p[n++];
        cd->rx_len++;
    }
    if (n && cd->backend.observers.live)
        uam_stream_observe_(&cd->backend, time, p, n);
    deliver(cd);
    return n;
}

void uam_chardev_quit(uam_chardev *cd)
{
    if (cd->on_quit)
        cd->on_quit(cd->quit_ctx);
}

void uam_chardev_set_quit_handler(uam_chardev *cd, void (*fn)(void *ctx), void *ctx)
{
    cd->on_quit = fn;
    cd->quit_ctx = ctx;
}

void uam_chardev_hold(uam_chardev *cd, bool hold)
{
    if (!cd)
        return;
    cd->held = hold;
    if (!hold)
        uam_chardev_accept_input(cd);   /* fixed input refills, then delivers */
}

int uam_chardev_fd(uam_chardev *cd)
{
    /* Under a recorder keeping input, or a replayer: nothing to wait for (record.h). */
    return cd && cd->ops->fd && uam_gate_reads_(&cd->backend) ? cd->ops->fd(cd) : -1;
}

size_t uam_chardev_room(const uam_chardev *cd)
{
    return uam_gate_reads_(&cd->backend) ? UAM_CHARDEV_RXBUF - cd->rx_len : 0;
}

void uam_chardev_poll(uam_chardev *cd)
{
    if (!cd)
        return;
    if (cd->backend.gate)
        uam_gate_poll_(&cd->backend);
    /* Only read more from the host when there is room to keep it. */
    if (cd->ops->poll && cd->rx_len < UAM_CHARDEV_RXBUF && uam_gate_reads_(&cd->backend))
        cd->ops->poll(cd);
    deliver(cd);
}

int uam_chardev_add_tap(uam_chardev *cd, uam_chardev_tap_fn fn, void *ctx)
{
    return cd && fn ? uam_subs_add(&cd->taps, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_chardev_remove_tap(uam_chardev *cd, int id)
{
    if (cd)
        uam_subs_remove(&cd->taps, id);
}
