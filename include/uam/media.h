/*
 * uam/media.h - The media base: what stands between a device that keeps sectors and its stores
 * (blockdev.h). A library a device embeds, one uam_media for each drive it has: which medium
 * is in the drive, requests that take time, and the state of both.
 *
 *     typedef struct my_disk { uam_device dev; uam_media a; ... } my_disk;
 *
 *     uam_media_init(&d->a, &d->dev, "a", 512, my_done, my_changed, d);   // create function
 *     uam_media_set_latency(&d->a, 2000, 50);
 *     uam_media_declare(&d->a, bd, true);                                 // the board's, too
 *     ...
 *     if (uam_media_read(&d->a, tag, lba, n) != UAM_OK)                   // a register write
 *         ...refused: nothing in, beyond the medium...
 *     static void my_done(void *ctx, uint32_t tag, uam_status st, const uint8_t *data,
 *                         uint32_t len);                                  // completed
 *     uam_media_cancel(&d->a);                                            // reset, detach
 *     uam_media_save(&d->a, w);                                           // last in its save
 *     uam_media_restore(&d->a, r);                                        // and its restore
 *
 * The drive's name to people, tools and a log is DEVICE.DRIVE ("disk0.a"). The base has no
 * partitions, no geometry and no erase blocks: those are the device's, as is what the guest
 * sees of all this (a status, a "changed" flag, an interrupt).
 *
 * Media. What a drive may ever hold is declared before sealing, as a slot's occupants are
 * (slot.h), and numbered from 1 in that order. The device takes each store (uam_backend_take).
 * A change of medium allocates nothing and frees nothing; what was written to a medium stays
 * with it while it is out.
 *
 * Changing it goes the way a change of a slot goes, by the same code (REDESIGN 25.8):
 *   - in the run (a register write, a rule, uam-run's --medium): uam_media_request, made by a
 *     timer of the machine's root clock, between two blocks. One request stands at a time; it
 *     is part of the run and in every snapshot; a reset leaves it standing;
 *   - from outside the run (a person, a tool, the host program): uam_media_change, which is
 *     input: made at the tick after the one it was asked for at, the last thing of its tick,
 *     with a recorder or without one. A recorder logs it, a replay makes it at its tick
 *     (record.h). In no snapshot until it is made, and a restore drops it.
 * At the tick of a change the medium comes out, every request still waiting fails in the order
 * made (`done` with UAM_ERR_FAULT, uam_media_now giving NULL), the new medium goes in, and
 * `changed` is called. A change to what is in already does nothing at all. A device parked out
 * of its slot has its media changed too, and is not told: its reset, as it is put in, looks at
 * uam_media_now.
 *
 * Requests complete in the order made, each once: `done` is called with the request's tag. With
 * no latency (the default) that is inside the request; else by a timer of the device's clock,
 * as many ticks after the request as its latency, or together with the request before it if
 * that one is later: all that are due at a tick complete one after the other, no change of medium
 * between them. The time is the declared one, never the host's. A read brings what the
 * medium holds at its completion. A write's data is copied when it is asked for and reaches
 * the medium at its completion. Inside `done` and `changed` the device may make requests and ask
 * for a change.
 *
 * State. uam_media_save writes, only where there is something to say, which medium is in, the
 * request for a change that stands and the requests waiting, a write's data among them; then
 * what was written to every declared medium (uam_blockdev_save), in or out. Where one medium is
 * declared, it is in and nothing waits, that is the bytes of a controller that calls
 * uam_blockdev_save itself (none, of a store that keeps nothing in memory); a drive with no
 * medium declared writes nothing. A restore calls neither `done` nor `changed`: the device
 * restores its own state. It costs next to nothing where no medium was written to since the
 * snapshot; else what the snapshot holds of a medium written to is put back, sector by sector. A drive of
 * several media refuses the snapshot of one whose media have other names or another order.
 *
 * Dependencies: blockdev.h, device.h, state.h.
 */
#ifndef UAM_MEDIA_H
#define UAM_MEDIA_H

#include "uam/blockdev.h"
#include "uam/common.h"
#include "uam/device.h"
#include "uam/state.h"

/* A drive: a member of the device's struct. Its field is the library's. */
typedef struct uam_media { struct uam_drive *d; } uam_media;

/* Request `tag` completed. UAM_OK: a read's `data` and `len` are what it brought, valid until
 * the callback returns or makes a request; NULL and 0 for a write. Else NULL and 0:
 * UAM_ERR_FAULT, the medium was taken out (uam_media_now is NULL then), or the store failed;
 * what the store said. */
typedef void (*uam_media_done)(void *ctx, uint32_t tag, uam_status st, const uint8_t *data,
                               uint32_t len);
/* What is in changed, to `now` (NULL: empty). */
typedef void (*uam_media_changed)(void *ctx, uam_blockdev *now);

/*
 * Building, before sealing. uam_media_init: in the device's create function, once the device is
 * placed (uam_device_new); an empty drive of dev, `drive` naming it among dev's: [a-z0-9_-]+.
 * Its requests count in sectors of `sector_size` bytes. `changed` may be NULL. A failure is
 * logged, and leaves a drive that refuses everything.
 */
void       uam_media_init(uam_media *d, uam_device *dev, const char *drive, uint32_t sector_size,
                          uam_media_done done, uam_media_changed changed, void *ctx);
/* Ticks of the device's clock from a request to its completion: per_request, and per_sector for
 * each sector of it. Both 0 (the default): at once, inside the request. */
void       uam_media_set_latency(uam_media *d, uint64_t per_request, uint64_t per_sector);
/* A medium the drive may hold; `initial`: it is in at power-on (one at most; else the drive is
 * empty). UAM_ERR_SEALED: the world is sealed. UAM_ERR_INVALID: no store, one of another world or
 * of another sector size, one a device took already, a second initial one. UAM_ERR_NOMEM. Each
 * logged. */
uam_status uam_media_declare(uam_media *d, uam_blockdev *bd, bool initial);

/* What is in; NULL: the drive is empty. */
uam_blockdev *uam_media_now(const uam_media *d);

/*
 * In the run of the device's machine: put bd in, or NULL: take out what is in, at tick `when` of
 * the machine's root clock (uam_machine_clock); at or before now: the next tick. A later request
 * replaces the one that stands. UAM_ERR_INVALID, logged: the world is not sealed, or bd is not
 * one of the drive's media.
 */
uam_status uam_media_request(uam_media *d, uam_blockdev *bd, uint64_t when);
/*
 * From outside the run, on the thread that runs the world, between runs or at a host poll: the
 * same at the next tick, as input (above). One asked for before the last has entered takes its
 * place; a request of the run's is left standing. UAM_ERR_INVALID, logged: as for a request.
 * UAM_ERR_ILLEGAL, logged: while a replay follows its log on the machine, after a recorder was
 * told to stop its input, or on a world whose runner is the threaded one.
 */
uam_status uam_media_change(uam_media *d, uam_blockdev *bd);

/*
 * Read or write `sectors` sectors from lba on. UAM_OK: `done` is called once, unless the
 * request is cancelled. Anything else refuses the request, and `done` is not called for it:
 * UAM_ERR_FAULT, the drive is empty; UAM_ERR_INVALID, no sectors, 4 GiB or more of them, some
 * beyond the medium, or a request before sealing; UAM_ERR_ILLEGAL, a write to a read-only
 * medium; UAM_ERR_NOMEM. Nothing is logged: a guest can cause each of them. How many requests
 * wait is the device's to bound.
 */
uam_status uam_media_read(uam_media *d, uint32_t tag, uint64_t lba, uint32_t sectors);
uam_status uam_media_write(uam_media *d, uint32_t tag, uint64_t lba, const void *data,
                           uint32_t sectors);
/* Every request still waiting is dropped: `done` is not called, a write writes nothing. In the
 * device's reset and detach ops, so that a parked device has nothing armed. What is in the
 * drive, and a change asked for, stay. */
void       uam_media_cancel(uam_media *d);
/* The requests waiting. */
unsigned   uam_media_waiting(const uam_media *d);

/* The last things of the device's own save and restore, its drives in one order. */
void       uam_media_save(uam_media *d, uam_state_writer *w);
void       uam_media_restore(uam_media *d, uam_state_reader *r);

/* For tools. DEVICE.DRIVE; the media in the order declared (NULL beyond the last); the medium of
 * store name `name`, or NULL. */
const char   *uam_media_name(const uam_media *d);
unsigned      uam_media_count(const uam_media *d);
uam_blockdev *uam_media_at(const uam_media *d, unsigned i);
uam_blockdev *uam_media_find(const uam_media *d, const char *name);
/* Whether a request for a change stands, or a change from outside has not entered, and then what
 * it puts in (*bd; NULL: takes out) and when (UINT64_MAX: once the world has woken the
 * machine). */
bool          uam_media_pending(const uam_media *d, uam_blockdev **bd, uint64_t *when);
bool          uam_media_asked(const uam_media *d, uam_blockdev **bd, uint64_t *when);
/* The machine's drives in the order made: the first after `after` (NULL: the first), NULL after
 * the last; the one called DEVICE.DRIVE, or NULL. */
uam_media    *uam_machine_next_media(uam_machine *m, const uam_media *after);
uam_media    *uam_machine_find_media(uam_machine *m, const char *name);

#endif /* UAM_MEDIA_H */
