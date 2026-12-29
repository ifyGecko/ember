/*
 * uam/blockdev.h - Block device interface: fixed-size sectors between a guest
 * storage controller (the frontend: AHCI, NVMe) and the host (the backend: a
 * disk image file, or host memory).
 *
 * Devices depend only on this header and call the ops through the inline
 * wrappers. Transfers are whole sectors of `sector_size` bytes.
 *
 * A blockdev is a store, a backend (backend.h): a brick of the world, opened
 * under a name and freed by the world after its machines. It says which store
 * it is (uam_backend_store_mode): read-only refuses writes; volatile, the
 * default, keeps every write in host memory, so the image file never changes
 * (every run starts from the same image, can be restored, fuzzed and
 * recorded); persistent writes through to the file, and is asked for by name
 * (UAM_BLK_WRITE_THROUGH). The storage controller it is attached to takes it
 * (uam_backend_take): a persistent store is noted then with the controller's
 * machine (uam_machine_note_write_through), since no snapshot restore undoes a
 * write to the host file: fuzzing, recording and replaying the machine are
 * refused.
 *
 * Backends are created in src/host (uam_blockdev_open_file, uam_blockdev_create_memory).
 * A device that keeps sectors may put the media base between itself and its stores
 * (media.h): which one is in, requests that take time, their state.
 *
 * Snapshots: what a volatile backend keeps in memory (the sectors written
 * since it was opened) is machine state. The storage controller a backend is
 * attached to saves it at the end of its own state with uam_blockdev_save and
 * reads it back with uam_blockdev_load, one call per attached backend in a
 * fixed order; a restore then sees the disk as it was when the snapshot was
 * taken. Restoring the snapshot the backend last saved or restored, with no
 * write since, costs next to nothing (snapshot ids, state.h). A backend with
 * nothing in memory (read-only, or persistent) saves nothing: its file is
 * host state. A snapshot does not name the image; a recorder's log does
 * (record.h), by its identity (uam_blockdev_identity).
 *
 * Dependencies: common.h, state.h, backend.h.
 */
#ifndef UAM_BLOCKDEV_H
#define UAM_BLOCKDEV_H

#include "uam/backend.h"
#include "uam/common.h"
#include "uam/state.h"

typedef struct uam_blockdev uam_blockdev;

typedef struct uam_blockdev_ops {
    uam_backend_ops backend;   /* .brick.type = "blockdev-file", "blockdev-memory", .destroy */
    uam_status (*read)(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t count);
    uam_status (*write)(uam_blockdev *bd, uint64_t lba, const void *buf, uint32_t count);
    uam_status (*flush)(uam_blockdev *bd);
    /* Optional, together: the contents a snapshot holds (see above). */
    void       (*save)(uam_blockdev *bd, uam_state_writer *w);
    void       (*load)(uam_blockdev *bd, uam_state_reader *r);
    /* Optional: read what the store held when it was opened, without what was written over
     * it (uam_blockdev_identity reads all of it so). UAM_ERR_ILLEGAL where that is gone (a
     * persistent store written to). */
    uam_status (*read_image)(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t count);
} uam_blockdev_ops;

struct uam_blockdev {
    uam_backend             backend;   /* first member: the brick (backend.h); its mode */
    const uam_blockdev_ops *ops;
    uint64_t sectors;
    uint32_t sector_size;
    uint32_t cut;                      /* bytes of the image beyond its last whole sector, which
                                        * the store leaves out */
    bool     has_identity;             /* uam_blockdev_identity's answer, kept */
    uint64_t identity;
};

enum {
    UAM_BLK_READONLY      = 1u << 0,
    UAM_BLK_WRITE_THROUGH = 1u << 1,   /* writes reach the host file (a persistent store) */
};                                     /* neither: volatile (a host-memory overlay) */

/* For a backend implementation: `size` bytes (at least sizeof(uam_blockdev)), zeroed,
 * beginning with the blockdev, a store of `mode`, opened in w as `name` (backend.h). NULL,
 * with the reason logged: the name is not one or is taken (the line names the holder), out
 * of memory. */
void *uam_blockdev_new(uam_world *w, const char *name, size_t size, const uam_blockdev_ops *ops,
                       uam_store_mode mode);

/* A disk image file, opened in w as `name`; its size is rounded down to whole sectors (`cut`
 * says by how much).
 * flags: none (volatile), UAM_BLK_READONLY or UAM_BLK_WRITE_THROUGH. NULL, logged: the file
 * cannot be opened (for writing, when written through), the flags are both or others, the
 * sector size is not a power of two up to 8 KiB, or the name is refused. */
uam_blockdev *uam_blockdev_open_file(uam_world *w, const char *name, const char *path,
                                     uint32_t sector_size, unsigned flags);

/* A store in host memory, placed in w as `name`: `sectors` sectors of zeros, volatile. What a
 * board writes into it before the run is what was written since it was opened, as a guest's
 * writes are: state, in every snapshot (and written back sector by sector by a restore that
 * undoes a write), and not its identity, which is that of the zeros. NULL, logged: no sectors,
 * a sector size that is not a power of two up to 8 KiB, the name refused, out of memory. */
uam_blockdev *uam_blockdev_create_memory(uam_world *w, const char *name, uint64_t sectors,
                                         uint32_t sector_size);

/* A digest of what the store held when it was opened: the image (its whole sectors), without
 * what was written over it. The bytes alone: not the sector size, the path or the name. Reads
 * all of it once; the answer is kept. UAM_ERR_ILLEGAL: that is gone (a persistent store
 * written to before it was asked), or the backend cannot tell (no read_image); another
 * status: reading failed. */
uam_status uam_blockdev_identity(uam_blockdev *bd, uint64_t *digest);

/* The brick as a blockdev, or NULL if it is not one (or is NULL). */
static inline uam_blockdev *uam_brick_blockdev(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_BLOCKDEV ? (uam_blockdev *)(void *)be : NULL;
}

static inline uam_status uam_blockdev_read(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t n)
{
    if (lba > bd->sectors || n > bd->sectors - lba)
        return UAM_ERR_INVALID;
    return bd->ops->read(bd, lba, buf, n);
}
static inline uam_status uam_blockdev_write(uam_blockdev *bd, uint64_t lba, const void *buf,
                                            uint32_t n)
{
    if (bd->backend.mode == UAM_STORE_READ_ONLY)
        return UAM_ERR_ILLEGAL;
    if (lba > bd->sectors || n > bd->sectors - lba)
        return UAM_ERR_INVALID;
    return bd->ops->write(bd, lba, buf, n);
}
static inline uam_status uam_blockdev_flush(uam_blockdev *bd)
{
    return bd->ops->flush ? bd->ops->flush(bd) : UAM_OK;
}
/* For a storage controller's save/restore: bd may be NULL (an empty slot). */
static inline void uam_blockdev_save(uam_blockdev *bd, uam_state_writer *w)
{
    if (bd && bd->ops->save)
        bd->ops->save(bd, w);
}
static inline void uam_blockdev_load(uam_blockdev *bd, uam_state_reader *r)
{
    if (bd && bd->ops->load)
        bd->ops->load(bd, r);
}

#endif /* UAM_BLOCKDEV_H */
