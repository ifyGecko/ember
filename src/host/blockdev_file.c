/*
 * blockdev_file.c - The block backends (uam/blockdev.h): a disk image file, and a store in host
 * memory, which is a volatile one over an image of zeros (no file, fd -1).
 *
 * The volatile mode, the default, keeps written data in 64 KiB host chunks, allocated on
 * first write; reads take each sector from its chunk when one exists and
 * from the file otherwise. Snapshots save the written sectors (lba and data,
 * in lba order) and load them back; a load of the snapshot last saved or
 * loaded, with no write since, does nothing. Chunks stay allocated when a load
 * empties them: only their "written" bits are cleared.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "uam/blockdev.h"

#define CHUNK 65536u

typedef struct {
    uam_blockdev bd;
    int          fd;
    bool         overlay;
    uint8_t    **chunks;     /* volatile: one pointer per CHUNK of the disk */
    uint8_t     *present;    /* volatile: per-sector "written" bits, per chunk */
    uint64_t     nchunks;
    unsigned     spc;        /* sectors per chunk */
    uint64_t    *used;       /* volatile: indices of the allocated chunks */
    uint64_t     n_used, cap_used;
    bool         written;    /* volatile: written since the last save or load; persistent:
                              * written since it was opened */
    uint64_t     base_id;    /* the snapshot last saved or loaded (state.h ids), or 0 */
} file_bd;

static file_bd *from_bd(uam_blockdev *bd) { return UAM_CONTAINER_OF(bd, file_bd, bd); }

static uam_status file_read_raw(file_bd *f, uint64_t lba, uint8_t *buf, uint32_t n)
{
    uint64_t off = lba * f->bd.sector_size, len = (uint64_t)n * f->bd.sector_size;
    if (f->fd < 0) {   /* a store in memory: nothing written there is 0 */
        memset(buf, 0, len);
        return UAM_OK;
    }
    while (len) {
        ssize_t r = pread(f->fd, buf, len, (off_t)off);
        if (r <= 0)
            return UAM_ERR_FAULT;
        buf += r; off += (uint64_t)r; len -= (uint64_t)r;
    }
    return UAM_OK;
}

static bool sector_present(file_bd *f, uint64_t lba)
{
    uint64_t c = lba / f->spc;
    unsigned s = (unsigned)(lba % f->spc);
    return f->chunks[c] && (f->present[c * (f->spc / 8) + s / 8] >> (s % 8) & 1);
}

static uam_status fbd_read(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t n)
{
    file_bd *f = from_bd(bd);
    if (!f->overlay)
        return file_read_raw(f, lba, buf, n);
    uint8_t *p = buf;
    const uint32_t ss = bd->sector_size;
    for (uint32_t i = 0, k; i < n; i += k, p += (size_t)k * ss) {
        const uint64_t s = lba + i;
        k = 1;
        if (sector_present(f, s)) {
            memcpy(p, f->chunks[s / f->spc] + (s % f->spc) * ss, ss);
            continue;
        }
        while (k < n - i && !sector_present(f, s + k))   /* a run the file has: one read */
            k++;
        const uam_status st = file_read_raw(f, s, p, k);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}

/* The image as it was opened: under the overlay, the file. */
static uam_status fbd_read_image(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t n)
{
    file_bd *f = from_bd(bd);
    if (!f->overlay && f->written)
        return UAM_ERR_ILLEGAL;
    return file_read_raw(f, lba, buf, n);
}

/* Put one sector into the overlay. */
static bool overlay_put(file_bd *f, uint64_t s, const uint8_t *data)
{
    const uint32_t ss = f->bd.sector_size;
    uint64_t c = s / f->spc;
    unsigned k = (unsigned)(s % f->spc);
    if (!f->chunks[c]) {
        if (f->n_used == f->cap_used) {
            uint64_t ncap = f->cap_used ? 2 * f->cap_used : 16;
            uint64_t *nu = realloc(f->used, ncap * sizeof(*nu));
            if (!nu)
                return false;
            f->used = nu;
            f->cap_used = ncap;
        }
        if (!(f->chunks[c] = malloc(CHUNK)))
            return false;
        f->used[f->n_used++] = c;
    }
    memcpy(f->chunks[c] + (uint64_t)k * ss, data, ss);
    f->present[c * (f->spc / 8) + k / 8] |= (uint8_t)(1u << (k % 8));
    return true;
}

/* Forget every written sector: reads come from the file again. */
static void overlay_clear(file_bd *f)
{
    for (uint64_t i = 0; i < f->n_used; i++)
        memset(f->present + f->used[i] * (f->spc / 8), 0, f->spc / 8);
}

static uam_status fbd_write(uam_blockdev *bd, uint64_t lba, const void *buf, uint32_t n)
{
    file_bd *f = from_bd(bd);
    const uint32_t ss = bd->sector_size;
    f->written = true;
    if (!f->overlay) {
        const uint8_t *p = buf;
        uint64_t off = lba * ss, len = (uint64_t)n * ss;
        while (len) {
            ssize_t w = pwrite(f->fd, p, len, (off_t)off);
            if (w <= 0)
                return UAM_ERR_FAULT;
            p += w; off += (uint64_t)w; len -= (uint64_t)w;
        }
        return UAM_OK;
    }
    const uint8_t *p = buf;
    for (uint32_t i = 0; i < n; i++, p += ss)
        if (!overlay_put(f, lba + i, p))
            return UAM_ERR_NOMEM;
    return UAM_OK;
}

static uam_status fbd_flush(uam_blockdev *bd)
{
    file_bd *f = from_bd(bd);
    if (bd->backend.mode == UAM_STORE_PERSISTENT)
        (void)fdatasync(f->fd);
    return UAM_OK;
}

/* Snapshot state: the sector size, then one array of (u64 lba, sector) entries. */
static void fbd_save(uam_blockdev *bd, uam_state_writer *w)
{
    file_bd *f = from_bd(bd);
    const uint32_t ss = bd->sector_size;
    uint64_t n = 0;
    for (uint64_t c = 0; c < f->nchunks; c++)
        if (f->chunks[c])
            for (unsigned k = 0; k < f->spc; k++)
                n += sector_present(f, c * f->spc + k);
    size_t len = (size_t)n * (8 + ss);
    uint8_t *blob = malloc(len ? len : 1), *q = blob;
    uam_state_put_u32(w, ss);
    if (!blob) {
        /* Out of memory: a length no load accepts, so that restoring this snapshot
         * fails instead of losing the disk's contents. */
        static const uint8_t bad = 0;
        uam_state_put_bytes(w, &bad, 1);
        return;
    }
    for (uint64_t c = 0; c < f->nchunks; c++) {
        if (!f->chunks[c])
            continue;
        for (unsigned k = 0; k < f->spc; k++) {
            uint64_t s = c * f->spc + k;
            if (!sector_present(f, s))
                continue;
            for (unsigned b = 0; b < 8; b++)
                q[b] = (uint8_t)(s >> (8 * b));
            memcpy(q + 8, f->chunks[c] + (uint64_t)k * ss, ss);
            q += 8 + ss;
        }
    }
    uam_state_put_bytes(w, blob, len);
    free(blob);
    f->base_id = uam_state_writer_id(w);
    f->written = false;
}

static void fbd_load(uam_blockdev *bd, uam_state_reader *r)
{
    file_bd *f = from_bd(bd);
    const uint32_t ss = bd->sector_size;
    if (!uam_state_ok(r))
        return;
    if (uam_state_at_end(r)) {
        /* A snapshot from before disks were saved: the disk as it was opened. */
        overlay_clear(f);
        f->base_id = 0;
        f->written = false;
        return;
    }
    uam_state_expect_u32(r, ss, "disk sector size");
    size_t len;
    const uint8_t *p = uam_state_get_ref(r, &len);
    if (!uam_state_ok(r))
        return;
    const uint64_t id = uam_state_reader_id(r);
    if (id && id == f->base_id && !f->written)
        return;   /* already holds exactly this */
    if (len % (8 + ss)) {
        uam_state_fail(r, "disk: written sectors of %zu bytes", len);
        return;
    }
    overlay_clear(f);
    for (; len; len -= 8 + ss, p += 8 + ss) {
        uint64_t s = 0;
        for (unsigned b = 0; b < 8; b++)
            s |= (uint64_t)p[b] << (8 * b);
        if (s >= bd->sectors) {
            uam_state_fail(r, "disk: sector %llu beyond the image", (unsigned long long)s);
            return;
        }
        if (!overlay_put(f, s, p + 8)) {
            uam_state_fail(r, "disk: out of memory");
            return;
        }
    }
    f->base_id = id;
    f->written = false;
}

static void fbd_destroy(uam_brick *brick)
{
    file_bd *f = (file_bd *)(void *)brick;
    if (f->chunks)
        for (uint64_t i = 0; i < f->nchunks; i++)
            free(f->chunks[i]);
    free(f->chunks);
    free(f->used);
    free(f->present);
    if (f->fd >= 0)
        close(f->fd);
}

/* "blockdev-file" whatever its mode, "blockdev-memory"; a volatile one saves its overlay. */
static const uam_blockdev_ops file_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "blockdev-file",
                            .destroy = fbd_destroy } },
    .read = fbd_read, .write = fbd_write, .flush = fbd_flush, .read_image = fbd_read_image,
};
static const uam_blockdev_ops volatile_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "blockdev-file",
                            .destroy = fbd_destroy } },
    .read = fbd_read, .write = fbd_write, .flush = fbd_flush, .save = fbd_save, .load = fbd_load,
    .read_image = fbd_read_image,
};
static const uam_blockdev_ops memory_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "blockdev-memory",
                            .destroy = fbd_destroy } },
    .read = fbd_read, .write = fbd_write, .flush = fbd_flush, .save = fbd_save, .load = fbd_load,
    .read_image = fbd_read_image,
};

static bool sector_size_ok(uint32_t n) { return n && !(n & (n - 1)) && n <= CHUNK / 8; }

/* f's overlay, empty, for its sectors. false: out of memory. */
static bool overlay_init(file_bd *f)
{
    f->overlay = true;
    f->spc = CHUNK / f->bd.sector_size;
    f->nchunks = f->bd.sectors / f->spc + (f->bd.sectors % f->spc != 0);
    f->chunks = calloc(f->nchunks ? f->nchunks : 1, sizeof(*f->chunks));
    f->present = calloc(f->nchunks ? f->nchunks : 1, f->spc / 8);
    return f->chunks && f->present;
}

uam_blockdev *uam_blockdev_create_memory(uam_world *w, const char *name, uint64_t sectors,
                                         uint32_t sector_size)
{
    if (!sector_size_ok(sector_size) || !sectors || sectors > INT64_MAX / sector_size) {
        uam_log(UAM_LOG_ERROR, "blockdev", "creating the store \"%s\" in memory: %llu sectors of "
                "%u bytes", name ? name : "", (unsigned long long)sectors, (unsigned)sector_size);
        return NULL;
    }
    file_bd *f = uam_blockdev_new(w, name, sizeof(*f), &memory_ops, UAM_STORE_VOLATILE);
    if (!f)
        return NULL;
    f->bd.sector_size = sector_size;
    f->bd.sectors = sectors;
    f->fd = -1;
    if (!overlay_init(f)) {
        uam_log(UAM_LOG_ERROR, "blockdev", "creating the store \"%s\" in memory: out of memory",
                name);
        uam_backend_close(&f->bd.backend);
        return NULL;
    }
    return &f->bd;
}

uam_blockdev *uam_blockdev_open_file(uam_world *w, const char *name, const char *path,
                                     uint32_t sector_size, unsigned flags)
{
    const bool ro = flags & UAM_BLK_READONLY, through = flags & UAM_BLK_WRITE_THROUGH;
    const bool overlay = !ro && !through;
    if (!sector_size_ok(sector_size) || (ro && through)
        || flags & ~(unsigned)(UAM_BLK_READONLY | UAM_BLK_WRITE_THROUGH)) {
        uam_log(UAM_LOG_ERROR, "blockdev", "opening the store \"%s\" of %s: sectors of %u bytes, "
                "flags 0x%x", name ? name : "", path, (unsigned)sector_size, flags);
        return NULL;
    }
    int fd = open(path, through ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        uam_log(UAM_LOG_ERROR, "blockdev", "opening the store \"%s\": cannot open %s%s: %s",
                name ? name : "", path, through ? " for writing" : "", strerror(errno));
        return NULL;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        uam_log(UAM_LOG_ERROR, "blockdev", "opening the store \"%s\": %s: %s", name ? name : "",
                path, strerror(errno));
        close(fd);
        return NULL;
    }
    file_bd *f = uam_blockdev_new(w, name, sizeof(*f), overlay ? &volatile_ops : &file_ops,
                                  ro ? UAM_STORE_READ_ONLY : overlay ? UAM_STORE_VOLATILE
                                                                     : UAM_STORE_PERSISTENT);
    if (!f) {
        close(fd);
        return NULL;
    }
    f->bd.sector_size = sector_size;
    f->bd.sectors = (uint64_t)sb.st_size / sector_size;
    f->bd.cut = (uint32_t)((uint64_t)sb.st_size % sector_size);
    f->fd = fd;
    if (overlay && !overlay_init(f)) {
        uam_backend_close(&f->bd.backend);
        return NULL;
    }
    return &f->bd;
}
