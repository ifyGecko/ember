/*
 * uam/chardev.h - Character device interface: a byte stream between a guest
 * device (the frontend: a UART, a debug console) and the host (the backend:
 * stdio, a file, a pty, a socket, a fixed input string).
 *
 * Devices depend only on this header. The frontend writes guest output with
 * uam_chardev_write() and registers handlers for input:
 *
 *     uam_chardev_set_frontend(cd, my_can_receive, my_receive, dev);
 *     ...when the guest drains the RX FIFO:  uam_chardev_accept_input(cd);
 *
 * Input is never dropped: the chardev buffers what the frontend cannot take
 * yet and delivers it when the frontend calls uam_chardev_accept_input().
 *
 * A chardev is a backend (backend.h): a brick of the world, opened under a
 * name and freed by the world after its machines. Backends are created in
 * src/host (uam/host.h). Input enters only through uam_stream_input
 * (backend.h), stamped with its virtual time. Input from a host file
 * descriptor arrives when the host loop polls it; a backend created with fixed input
 * (uam_chardev_buffer_create) delivers it as soon as a frontend is attached,
 * which keeps runs deterministic. A device sets its frontend in its seal op:
 * the chardev records the device as the one that took it.
 *
 * Holding: the owner can hold input back (uam_chardev_hold) while the
 * machine is being set up. Fixed input is otherwise handed to the device
 * when the board attaches it, and a device reset that clears its receive
 * FIFO, or a snapshot restore that replaces it, would discard it. Hold the
 * chardev from creation until the run starts, then release it: input queued
 * meanwhile is delivered then.
 *
 * Dependencies: common.h, backend.h.
 */
#ifndef UAM_CHARDEV_H
#define UAM_CHARDEV_H

#include "uam/backend.h"
#include "uam/common.h"

#define UAM_CHARDEV_RXBUF 4096u

typedef struct uam_chardev uam_chardev;

/* An observer of guest output (uam_chardev_add_tap). */
typedef void (*uam_chardev_tap_fn)(void *ctx, const uint8_t *buf, size_t len);

typedef struct uam_chardev_ops {
    uam_backend_ops backend;   /* .brick.type = "chardev-stdio", .brick.destroy, .live */
    /* Guest -> host. Returns bytes accepted (backends never block the guest). */
    size_t (*write)(uam_chardev *cd, const void *buf, size_t len);
    /* Host file descriptor to wait on for input, or -1. */
    int    (*fd)(uam_chardev *cd);
    /* The fd is readable (or a poll timed out): read without blocking and
     * pass bytes to uam_stream_input() (backend.h). */
    void   (*poll)(uam_chardev *cd);
} uam_chardev_ops;

struct uam_chardev {
    uam_backend            backend;   /* first member: the brick (backend.h) */
    const uam_chardev_ops *ops;
    /* frontend */
    size_t (*can_receive)(void *ctx);
    void   (*receive)(void *ctx, const uint8_t *buf, size_t len);
    void    *fe_ctx;
    /* host input not yet taken by the frontend */
    uint8_t  rx[UAM_CHARDEV_RXBUF];
    size_t   rx_head, rx_len;
    bool     held;   /* uam_chardev_hold: queue input, deliver nothing */
    /* the backend asks to end the session (escape key, EOF on a script) */
    void   (*on_quit)(void *ctx);
    void    *quit_ctx;
    /* uam_chardev_add_tap: the observers of every byte the guest writes, before the
     * backend */
    uam_subs taps;
};

/* For a backend implementation: `size` bytes (at least sizeof(uam_chardev)), zeroed,
 * beginning with the chardev, opened in w as `name` (backend.h). NULL, with the reason
 * logged: the name is not one or is taken (the line names the holder), out of memory. */
void  *uam_chardev_new(uam_world *w, const char *name, size_t size, const uam_chardev_ops *ops);

/* The brick as a chardev, or NULL if it is not one (or is NULL). */
static inline uam_chardev *uam_brick_chardev(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_CHARDEV ? (uam_chardev *)(void *)be : NULL;
}

/* ---- frontend (device) side ---- */
size_t uam_chardev_write(uam_chardev *cd, const void *buf, size_t len);
void   uam_chardev_set_frontend(uam_chardev *cd, size_t (*can_receive)(void *ctx),
                                void (*receive)(void *ctx, const uint8_t *buf, size_t len),
                                void *ctx);
void   uam_chardev_accept_input(uam_chardev *cd);

/* ---- backend side ---- */
/* Input enters with uam_stream_input(&cd->backend, time, buf, len) (backend.h): queued,
 * and what the frontend accepts delivered; it returns the bytes queued (less than len
 * only if the ring is full). */
void   uam_chardev_quit(uam_chardev *cd);
/* Room for input now: the bytes the receive ring has free; 0 while a recorder keeps input
 * of the stream not entered yet (record.h): a backend reads no more from the host then. */
size_t uam_chardev_room(const uam_chardev *cd);

/* ---- owner side ---- */
void   uam_chardev_set_quit_handler(uam_chardev *cd, void (*fn)(void *ctx), void *ctx);
/* Observers of guest output (the runner's --trace console, the monitor's expect and tap),
 * any number: a subscriber list (common.h), each called with every byte the guest writes,
 * before the backend, in the order added. add returns an id (>= 0; -1 when out of memory
 * or fn is NULL); remove takes that id off, inside a call round too (the one removed is
 * not called again). Closing the chardev frees the list. */
int    uam_chardev_add_tap(uam_chardev *cd, uam_chardev_tap_fn fn, void *ctx);
void   uam_chardev_remove_tap(uam_chardev *cd, int id);
int    uam_chardev_fd(uam_chardev *cd);
/* Hold input back from the frontend (it stays queued), or release it and
 * deliver what is queued. */
void   uam_chardev_hold(uam_chardev *cd, bool hold);
void   uam_chardev_poll(uam_chardev *cd);

#endif /* UAM_CHARDEV_H */
