/*
 * uam/blockdev.h - Block device interface: fixed-size sectors between a guest
 * storage controller (the frontend: AHCI, NVMe) and the host (the backend: a
 * disk image file).
 *
 * Devices depend only on this header and call the ops through the inline
 * wrappers. Transfers are whole sectors of `sector_size` bytes. A backend
 * opened read-only refuses writes; one opened volatile keeps every write in
 * host memory, so the image file never changes (runs stay repeatable).
 *
 * Backends are created in src/host (uam_blockdev_open_file).
 *
 * Snapshots: what a volatile backend keeps in memory (the sectors written
 * since it was opened) is machine state. The storage controller a backend is
 * attached to saves it at the end of its own state with uam_blockdev_save and
 * reads it back with uam_blockdev_load, one call per attached backend in a
 * fixed order; a restore then sees the disk as it was when the snapshot was
 * taken. Restoring the snapshot the backend last saved or restored, with no
 * write since, costs next to nothing (snapshot ids, state.h). A backend with
 * nothing in memory (read-only, or writing through to its file) saves
 * nothing: its file is host state, and a restore does not undo writes to it
 * (the board says so with uam_machine_note_unrestorable).
 *
 * Dependencies: common.h, state.h.
 */
#ifndef UAM_BLOCKDEV_H
#define UAM_BLOCKDEV_H

#include "uam/common.h"
#include "uam/state.h"

typedef struct uam_blockdev uam_blockdev;

typedef struct uam_blockdev_ops {
    const char *type;
    uam_status (*read)(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t count);
    uam_status (*write)(uam_blockdev *bd, uint64_t lba, const void *buf, uint32_t count);
    uam_status (*flush)(uam_blockdev *bd);
    void       (*destroy)(uam_blockdev *bd);
    /* Optional, together: the contents a snapshot holds (see above). */
    void       (*save)(uam_blockdev *bd, uam_state_writer *w);
    void       (*load)(uam_blockdev *bd, uam_state_reader *r);
} uam_blockdev_ops;

struct uam_blockdev {
    const uam_blockdev_ops *ops;
    uint64_t sectors;
    uint32_t sector_size;
    bool     readonly;
};

enum {
    UAM_BLK_READONLY = 1u << 0,
    UAM_BLK_VOLATILE = 1u << 1,   /* writes go to a host-memory overlay */
};

/* A disk image file; its size is rounded down to whole sectors. */
uam_blockdev *uam_blockdev_open_file(const char *path, uint32_t sector_size, unsigned flags);

static inline uam_status uam_blockdev_read(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t n)
{
    if (lba > bd->sectors || n > bd->sectors - lba)
        return UAM_ERR_INVALID;
    return bd->ops->read(bd, lba, buf, n);
}
static inline uam_status uam_blockdev_write(uam_blockdev *bd, uint64_t lba, const void *buf,
                                            uint32_t n)
{
    if (bd->readonly)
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
static inline void uam_blockdev_close(uam_blockdev *bd)
{
    if (bd)
        bd->ops->destroy(bd);
}

#endif /* UAM_BLOCKDEV_H */
