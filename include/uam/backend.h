/*
 * uam/backend.h - Backends: the host side of a device, bricks of the world.
 *
 * A backend is where a console's bytes, a network's frames or a disk's blocks go to and
 * come from on the host. Each is a brick of kind UAM_KIND_BACKEND owned by the world: in
 * no machine's list and in no snapshot's brick list (a snapshot does not depend on which
 * backends a run opened), listed by uam_world_next after the bricks placed before it,
 * found by the path "/NAME" (uam_world_find), and freed by the world after its machines,
 * the last opened first. Its name follows the brick name rule ([a-z0-9_.-]+) and is
 * unique among the world's own bricks: opening a second backend of a name already taken
 * is refused, with a line naming the holder. A backend is opened at any time, before or
 * after the world's machines exist and after sealing.
 *
 * Every backend is one of three classes, each with its header: a character stream
 * (uam_chardev, chardev.h), a network stream (uam_netdev, netdev.h) or a block store
 * (uam_blockdev, blockdev.h). Each begins with a uam_backend, which begins with its brick,
 * and each type's ops begin with a uam_backend_ops, which begins with its brick type
 * ("chardev-stdio", "netdev-udp", "blockdev-file", ...). The constructors live in
 * src/host (uam/host.h, blockdev.h) and take the world and a name first:
 *
 *     uam_chardev *cd = uam_chardev_open(w, "console", "stdio");
 *
 * A backend implementation allocates its instance with uam_chardev_new, uam_netdev_new or
 * uam_blockdev_new, which zero it, copy the name, and place it in the world; its brick
 * type's destroy op frees what it allocated itself, never the instance, which the world
 * frees.
 *
 * Taken. A device takes a stream in its seal op, by setting the stream's frontend
 * (uam_chardev_set_frontend, uam_netdev_set_frontend): the stream records the brick whose
 * seal op is running as its taker, and lets go of it when the frontend is set to none. A
 * storage controller says it took a store with uam_backend_take, when the store is
 * attached to it.
 *
 * Live. A stream whose input comes from the host as the machine runs (a terminal, a
 * socket, a host network interface, a link to a hub in another process that does not keep
 * exact time) is live: its type says so with UAM_BRICK_NONDETERMINISTIC, or, where it
 * depends on the instance, answers with its `live` op (whether its input is open now). A
 * stream is not live while it is held (uam_chardev_hold) or when it was opened for output
 * only. UAM_NEED_DETERMINISTIC (world.h) refuses a world where a live stream is taken by a
 * device of one of its machines, as the moment of the check finds it. File, buffer, string
 * and script streams are never live.
 *
 * Stores. A store says which it is: read-only, volatile (writes kept in host memory and
 * saved by its controller with its own state) or persistent (writes reach the host file).
 * A persistent store taken by a device notes that device's machine unrestorable
 * (uam_machine_note_unrestorable), so UAM_NEED_RESTORABLE refuses the machine without the
 * board saying so.
 *
 * Dependencies: brick.h.
 */
#ifndef UAM_BACKEND_H
#define UAM_BACKEND_H

#include "uam/brick.h"

typedef enum uam_backend_class {
    UAM_BACKEND_CHARDEV,    /* a character stream (chardev.h) */
    UAM_BACKEND_NETDEV,     /* a network stream (netdev.h) */
    UAM_BACKEND_BLOCKDEV,   /* a block store (blockdev.h) */
} uam_backend_class;

typedef enum uam_store_mode {
    UAM_STORE_READ_ONLY,    /* writes are refused */
    UAM_STORE_VOLATILE,     /* writes stay in host memory; snapshots hold them */
    UAM_STORE_PERSISTENT,   /* writes reach the host file; no restore undoes them */
} uam_store_mode;

typedef struct uam_backend uam_backend;

typedef struct uam_backend_ops {
    uam_brick_type brick;   /* .kind = UAM_KIND_BACKEND, .type = "chardev-stdio", .destroy;
                             * UAM_BRICK_NONDETERMINISTIC: a stream always live while open */
    /* Optional, streams: whether this instance's input comes from the host now (it is open
     * and the host feeds it). With UAM_BRICK_NONDETERMINISTIC set it is not asked. */
    bool (*live)(const uam_backend *b);
} uam_backend_ops;

struct uam_backend {                /* first member of every backend; authors read it */
    uam_brick          brick;       /* brick.machine is NULL: a brick of the world */
    uam_world         *world;
    uam_backend_class  cls;
    uam_store_mode     mode;        /* a store's */
    uam_brick         *taker;       /* the device that took it; NULL: none */
};

/* The backend as itself, or NULL if the brick is not one (or is NULL). */
static inline uam_backend *uam_brick_backend(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_BACKEND ? (uam_backend *)(void *)b : NULL;
}

/* Close a backend early: it leaves the world's list, its class lets go of what it holds
 * (a chardev's and a netdev's taps, a netdev's queued frames), its type's destroy op
 * runs, and it is freed. Its taker must have let go of it first (a device's destroy op).
 * NULL: nothing. Backends not closed are closed by their world, after its machines. */
void        uam_backend_close(uam_backend *b);

uam_world  *uam_backend_world(const uam_backend *b);
/* The brick that took the backend (a device), or NULL. */
uam_brick  *uam_backend_taker(const uam_backend *b);
/* A device takes (`by`) or lets go of (NULL) the backend. A persistent store taken by a
 * brick of a machine notes that machine unrestorable (machine.h); the status is that
 * call's. A storage controller calls it when a store is attached; a stream records its
 * taker when its frontend is set. */
uam_status  uam_backend_take(uam_backend *b, uam_brick *by);
/* Whether the stream is live now (above); false for a store. */
bool        uam_backend_live(const uam_backend *b);
/* A store's mode; streams are not stores (uam_backend_is_store). */
bool        uam_backend_is_store(const uam_backend *b);
uam_store_mode uam_backend_store_mode(const uam_backend *b);
/* "read-only", "volatile", "persistent". */
const char *uam_store_mode_name(uam_store_mode mode);
/* The brick whose seal op runs in b's world now (NULL: none): what takes a stream whose
 * frontend is set (chardev.h, netdev.h). */
uam_brick  *uam_backend_sealing(const uam_backend *b);

#endif /* UAM_BACKEND_H */
