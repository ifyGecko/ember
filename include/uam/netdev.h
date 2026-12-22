/*
 * uam/netdev.h - Network device interface: Ethernet frames between a guest
 * NIC/switch model (the frontend) and the host (the backend: a tap interface,
 * a UDP socket pair standing in for a cable or the radio "air", an
 * in-process pair; see uam/host.h). Capture (pcap) attaches as a tap
 * (uam_netdev_add_tap).
 *
 * Devices depend only on this header:
 *
 *     uam_netdev_set_frontend(nd, can_receive, receive, link_changed, ctx);
 *     uam_netdev_send(nd, frame, len);           guest transmits
 *     uam_netdev_accept_input(nd);               the guest freed RX descriptors
 *
 * Frames are whole Ethernet frames without preamble or FCS. `receive` is
 * never called while a backend is still inside its `send`: frames a backend
 * produces while sending (a local answer, a loopback) are delivered just
 * before uam_netdev_send returns, as uam_netdev_accept_input would. A device's MAC
 * address is the device's (or board's) business, not the link's.
 *
 * Frames the frontend cannot take yet are queued (up to UAM_NETDEV_QUEUE)
 * and delivered on accept_input. Backends with a host fd stop reading it
 * while the queue is full (uam_netdev_can_input), so the host kernel holds
 * back further frames; frames pushed into a full queue anyway are dropped,
 * as a real link would.
 *
 * A netdev is a backend (backend.h): a brick of the world, opened under a name
 * and freed by the world after its machines. Frames enter only through
 * uam_stream_input (backend.h), stamped with their virtual time. A device sets its frontend in its
 * seal op: the netdev records the device as the one that took it.
 *
 * Dependencies: common.h, backend.h.
 */
#ifndef UAM_NETDEV_H
#define UAM_NETDEV_H

#include "uam/backend.h"
#include "uam/common.h"

#define UAM_NETDEV_MTU   9216u   /* largest frame carried (jumbo-safe) */
#define UAM_NETDEV_QUEUE 64u
#define UAM_NETDEV_MIN_FRAME 60u /* shortest Ethernet frame on a wire (without FCS) */

typedef struct uam_netdev uam_netdev;

typedef struct uam_netdev_ops {
    uam_backend_ops backend;   /* .brick.type = "netdev-udp", .brick.destroy, .live */
    /* Guest -> host. Returns false if the frame was dropped. */
    bool (*send)(uam_netdev *nd, const void *frame, size_t len);
    int  (*fd)(uam_netdev *nd);            /* -1 if none */
    void (*poll)(uam_netdev *nd);          /* read frames, pass to uam_stream_input() */
} uam_netdev_ops;

typedef struct uam_netdev_frame {
    uint16_t len;
    uint8_t *data;
} uam_netdev_frame;

struct uam_netdev {
    uam_backend           backend;   /* first member: the brick (backend.h) */
    const uam_netdev_ops *ops;
    bool                  link_up;
    /* frontend */
    bool  (*can_receive)(void *ctx);
    void  (*receive)(void *ctx, const uint8_t *frame, size_t len);
    void  (*link_changed)(void *ctx, bool up);
    void   *fe_ctx;
    /* queued host -> guest frames */
    uam_netdev_frame q[UAM_NETDEV_QUEUE];
    unsigned         q_head, q_len;
    uint64_t         rx_dropped, tx_dropped;
    bool             in_send;    /* inside uam_netdev_send: defer deliveries */
    /* uam_netdev_add_tap: the observers of every frame in both directions (pcap
     * capture) */
    uam_subs         taps;
};

/* An observer of every frame (uam_netdev_add_tap): `frame` with each one, before the
 * backend sends it (to_host) or the frontend gets it; `release` (optional) once the
 * observer is removed or the netdev closed. */
typedef struct uam_netdev_tap {
    void (*frame)(void *ctx, const uint8_t *frame, size_t len, bool to_host);
    void (*release)(void *ctx);
} uam_netdev_tap;

/* For a backend implementation: `size` bytes (at least sizeof(uam_netdev)), zeroed,
 * beginning with the netdev (its line up), opened in w as `name` (backend.h). NULL, with
 * the reason logged: the name is not one or is taken (the line names the holder), out of
 * memory. */
void *uam_netdev_new(uam_world *w, const char *name, size_t size, const uam_netdev_ops *ops);

/* The brick as a netdev, or NULL if it is not one (or is NULL). */
static inline uam_netdev *uam_brick_netdev(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_NETDEV ? (uam_netdev *)(void *)be : NULL;
}

/* ---- frontend (device) side ---- */
bool uam_netdev_send(uam_netdev *nd, const void *frame, size_t len);
void uam_netdev_set_frontend(uam_netdev *nd, bool (*can_receive)(void *ctx),
                             void (*receive)(void *ctx, const uint8_t *frame, size_t len),
                             void (*link_changed)(void *ctx, bool up), void *ctx);
void uam_netdev_accept_input(uam_netdev *nd);

/* ---- backend side ---- */
/* A frame enters with uam_stream_input(&nd->backend, time, frame, len) (backend.h). */
/* Room in the host -> guest queue: a backend should read more host frames. false while a
 * recorder keeps frames of the stream not entered yet (record.h). */
bool uam_netdev_can_input(const uam_netdev *nd);
void uam_netdev_set_link(uam_netdev *nd, bool up);

/* ---- owner side ---- */
int  uam_netdev_fd(uam_netdev *nd);
void uam_netdev_poll(uam_netdev *nd);
/* Observers of every frame, any number: a subscriber list (common.h), called in the order
 * added. add returns an id (>= 0; -1 when out of memory or tap is NULL); `tap` must outlive
 * the subscription. remove takes that id off, inside a call round too (the one removed is
 * not called again), and calls its release; closing the netdev releases every one left. */
int  uam_netdev_add_tap(uam_netdev *nd, const uam_netdev_tap *tap, void *ctx);
void uam_netdev_remove_tap(uam_netdev *nd, int id);

#endif /* UAM_NETDEV_H */
