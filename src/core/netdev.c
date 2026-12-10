/*
 * netdev.c - Network device plumbing shared by all backends (uam/netdev.h).
 *
 * Queues host -> guest frames until the frontend can take them. No host I/O.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/netdev.h"

void uam_netdev_init(uam_netdev *nd, const uam_netdev_ops *ops)
{
    memset(nd, 0, sizeof(*nd));
    nd->ops = ops;
    nd->link_up = true;
}

static void deliver(uam_netdev *nd)
{
    while (!nd->in_send && nd->q_len && nd->receive && (!nd->can_receive || nd->can_receive(nd->fe_ctx))) {
        uam_netdev_frame f = nd->q[nd->q_head];
        nd->q_head = (nd->q_head + 1) % UAM_NETDEV_QUEUE;
        nd->q_len--;
        nd->receive(nd->fe_ctx, f.data, f.len);
        free(f.data);
    }
}

/* Hand a frame to every tap, in the order added. */
static void tell_taps(uam_netdev *nd, const void *frame, size_t len, bool to_host)
{
    for (uint32_t i = 0, n = uam_subs_begin(&nd->taps); i < n; i++) {
        uam_sub e;
        if (uam_subs_at(&nd->taps, i, &e))
            ((const uam_netdev_tap *)e.obj)->frame(e.ctx, frame, len, to_host);
    }
    uam_subs_end(&nd->taps);
}

bool uam_netdev_send(uam_netdev *nd, const void *frame, size_t len)
{
    if (!nd || len > UAM_NETDEV_MTU)
        return false;
    if (nd->taps.live)
        tell_taps(nd, frame, len, true);
    nd->in_send = true;
    bool ok = nd->link_up && nd->ops->send && nd->ops->send(nd, frame, len);
    nd->in_send = false;
    if (!ok)
        nd->tx_dropped++;
    deliver(nd);   /* anything the backend answered meanwhile */
    return ok;
}

void uam_netdev_set_frontend(uam_netdev *nd, bool (*can_receive)(void *ctx),
                             void (*receive)(void *ctx, const uint8_t *frame, size_t len),
                             void (*link_changed)(void *ctx, bool up), void *ctx)
{
    if (!nd)
        return;
    nd->can_receive = can_receive;
    nd->receive = receive;
    nd->link_changed = link_changed;
    nd->fe_ctx = ctx;
    if (link_changed)
        link_changed(ctx, nd->link_up);
    deliver(nd);
}

void uam_netdev_accept_input(uam_netdev *nd)
{
    if (nd)
        deliver(nd);
}

void uam_netdev_input(uam_netdev *nd, const void *frame, size_t len)
{
    if (len > UAM_NETDEV_MTU || !nd->link_up) {
        nd->rx_dropped++;
        return;
    }
    if (nd->taps.live)
        tell_taps(nd, frame, len, false);
    if (nd->receive && !nd->q_len && !nd->in_send
        && (!nd->can_receive || nd->can_receive(nd->fe_ctx))) {
        nd->receive(nd->fe_ctx, frame, len);
        return;
    }
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy || nd->q_len == UAM_NETDEV_QUEUE) {
        free(copy);
        nd->rx_dropped++;
        return;
    }
    memcpy(copy, frame, len);
    nd->q[(nd->q_head + nd->q_len) % UAM_NETDEV_QUEUE] = (uam_netdev_frame){ (uint16_t)len, copy };
    nd->q_len++;
    deliver(nd);
}

bool uam_netdev_can_input(const uam_netdev *nd)
{
    return nd->q_len < UAM_NETDEV_QUEUE;
}

void uam_netdev_set_link(uam_netdev *nd, bool up)
{
    if (nd->link_up == up)
        return;
    nd->link_up = up;
    if (nd->link_changed)
        nd->link_changed(nd->fe_ctx, up);
}

int uam_netdev_fd(uam_netdev *nd)
{
    return nd && nd->ops->fd ? nd->ops->fd(nd) : -1;
}

void uam_netdev_poll(uam_netdev *nd)
{
    if (!nd)
        return;
    if (nd->ops->poll)
        nd->ops->poll(nd);
    deliver(nd);
}

int uam_netdev_add_tap(uam_netdev *nd, const uam_netdev_tap *tap, void *ctx)
{
    return nd && tap && tap->frame ? uam_subs_add(&nd->taps, NULL, tap, ctx) : -1;
}

void uam_netdev_remove_tap(uam_netdev *nd, int id)
{
    for (uint32_t i = 0; nd && id >= 0 && i < nd->taps.n; i++) {
        const uam_sub e = nd->taps.v[i];
        if (e.id != id)
            continue;
        uam_subs_remove(&nd->taps, id);
        const uam_netdev_tap *t = e.obj;
        if (t->release)
            t->release(e.ctx);
        return;
    }
}

void uam_netdev_destroy(uam_netdev *nd)
{
    if (!nd)
        return;
    while (nd->q_len) {
        free(nd->q[nd->q_head].data);
        nd->q_head = (nd->q_head + 1) % UAM_NETDEV_QUEUE;
        nd->q_len--;
    }
    for (uint32_t i = 0; i < nd->taps.n; i++) {
        const uam_netdev_tap *t = nd->taps.v[i].obj;
        if (nd->taps.v[i].id >= 0 && t->release)
            t->release(nd->taps.v[i].ctx);
    }
    uam_subs_free(&nd->taps);
    if (nd->ops->destroy)
        nd->ops->destroy(nd);
}
