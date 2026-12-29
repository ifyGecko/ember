/*
 * media.c - The media base (uam/media.h, REDESIGN 25.6): a drive's media, the requests waiting
 * on it, and the state of both. A change of medium is asked for and made by change.h.
 *
 * A drive's memory is apart from its device's and freed after every brick: a device's destroy
 * op may still cancel its requests.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/change.h"
#include "uam/machine_core.h"
#include "uam/media.h"
#include "uam/name.h"

/* A request waiting. */
typedef struct drive_req {
    bool     write;
    uint32_t tag, sectors;
    uint64_t lba;
    uint64_t due;               /* ticks of the device's clock */
    uint8_t *data;              /* a write's; the memory is kept for the place's next request */
    size_t   cap;
} drive_req;

typedef struct uam_drive {
    uam_media        *pub;
    uam_device       *dev;
    char             *name;     /* DEVICE.DRIVE */
    uint32_t          mark;     /* what leads its state: MARK + its number among dev's drives */
    uint32_t          sector_size;
    uam_media_done    done;
    uam_media_changed changed;
    void             *ctx;
    uint64_t          per_request, per_sector;
    uam_blockdev    **media;    /* medium k is media[k - 1] */
    uint32_t          n_media;
    uint32_t          names;    /* a hash of their names, in order */
    uint32_t          in;       /* which is in; 0: none */
    uam_blockdev     *now;      /* the same, as a store */
    uam_change        chg;
    drive_req        *q;        /* a ring of `cap` (a power of two): n waiting from `head` on */
    uint32_t          head, n, cap;
    uam_timer         t;        /* armed for the first of them while any waits */
    uint8_t          *buf;      /* what a read brings */
    size_t            buf_cap;
    struct uam_drive *next;     /* on the machine's list */
} uam_drive;

/* What leads the state of a device's first drive where there is something to say, of its second
 * one more, and so on. A store's own state begins with its sector size, a power of two up to
 * 8 KiB, which none of them is; and a drive that wrote nothing is not taken for the next. */
#define MARK UINT32_C(0x4944454D)   /* "MEDI" */

static uam_machine *machine_of(const uam_drive *d) { return d->dev->brick.machine; }

static uint32_t index_of(const uam_drive *d, const uam_blockdev *bd)
{
    for (uint32_t k = 0; bd && k < d->n_media; k++)
        if (d->media[k] == bd)
            return k + 1;
    return 0;
}

static uam_blockdev *medium(const uam_drive *d, uint32_t k) { return k ? d->media[k - 1] : NULL; }

static void set_in(uam_drive *d, uint32_t k)
{
    d->in = k;
    d->now = medium(d, k);
}

/* ---- requests ------------------------------------------------------------------------------- */

static drive_req *req_at(const uam_drive *d, uint32_t i)
{
    return &d->q[(d->head + i) & (d->cap - 1)];
}

static bool room(uint8_t **p, size_t *cap, size_t len)
{
    if (len <= *cap)
        return true;
    uint8_t *v = realloc(*p, len);
    if (!v)
        return false;
    *p = v;
    *cap = len;
    return true;
}

/* A place behind the last one waiting, not counted yet; NULL: out of memory. */
static drive_req *req_new(uam_drive *d)
{
    if (d->n == d->cap) {
        const uint32_t cap = d->cap ? 2 * d->cap : 4;
        drive_req *q = calloc(cap, sizeof(*q));
        if (!q)
            return NULL;
        for (uint32_t i = 0; i < d->n; i++)
            q[i] = *req_at(d, i);
        free(d->q);
        d->q = q;
        d->cap = cap;
        d->head = 0;
    }
    return req_at(d, d->n);
}

/* The first one waiting leaves the queue. Its place keeps its data until another takes it. */
static const drive_req *req_pop(uam_drive *d)
{
    const drive_req *r = req_at(d, 0);
    d->head = (d->head + 1) & (d->cap - 1);
    d->n--;
    return r;
}

static void timer_off(uam_drive *d)
{
    if (d->t.armed)
        uam_clock_cancel(uam_device_clock(d->dev), &d->t);
}

/* Bring in what the medium in holds, and tell the device. */
static uam_status finish_read(uam_drive *d, uint32_t tag, uint64_t lba, uint32_t sectors)
{
    const size_t len = (size_t)sectors * d->sector_size;
    if (!room(&d->buf, &d->buf_cap, len))
        return UAM_ERR_NOMEM;
    const uam_status st = uam_blockdev_read(d->now, lba, d->buf, sectors);
    if (st == UAM_OK)
        d->done(d->ctx, tag, st, d->buf, (uint32_t)len);
    else
        d->done(d->ctx, tag, st, NULL, 0);
    return UAM_OK;
}

/* The first request waiting is due, and with it every one of the same tick. */
static void req_fire(void *ctx)
{
    uam_drive *d = ctx;
    const uint64_t due = req_at(d, 0)->due;
    while (d->n && req_at(d, 0)->due <= due) {   /* (one asked for by `done` comes later) */
        const drive_req r = *req_pop(d);
        if (r.write)
            d->done(d->ctx, r.tag, uam_blockdev_write(d->now, r.lba, r.data, r.sectors), NULL, 0);
        else if (finish_read(d, r.tag, r.lba, r.sectors) != UAM_OK)
            d->done(d->ctx, r.tag, UAM_ERR_NOMEM, NULL, 0);
    }
    if (d->n && !d->t.armed)
        uam_clock_arm(uam_device_clock(d->dev), &d->t, req_at(d, 0)->due);
}

/* Whether a request fits what is in. */
static uam_status check(const uam_drive *d, uint64_t lba, uint32_t sectors, bool write)
{
    if (!d || !machine_of(d)->joined)
        return UAM_ERR_INVALID;
    const uam_blockdev *bd = d->now;
    if (!bd)
        return UAM_ERR_FAULT;
    if (!sectors || sectors > UINT32_MAX / d->sector_size || lba > bd->sectors
        || sectors > bd->sectors - lba)
        return UAM_ERR_INVALID;
    return write && bd->backend.mode == UAM_STORE_READ_ONLY ? UAM_ERR_ILLEGAL : UAM_OK;
}

/* No latency, and nothing waits (a snapshot of a drive with one may have left something). */
static bool at_once(const uam_drive *d) { return !d->per_request && !d->per_sector && !d->n; }

static uint64_t add_sat(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

static uam_status enqueue(uam_drive *d, uint32_t tag, uint64_t lba, const void *data,
                          uint32_t sectors, bool write)
{
    drive_req *r = req_new(d);
    const size_t len = write ? (size_t)sectors * d->sector_size : 0;
    if (!r || !room(&r->data, &r->cap, len))
        return UAM_ERR_NOMEM;
    const uint64_t each = d->per_sector && sectors > UINT64_MAX / d->per_sector
                          ? UINT64_MAX : sectors * d->per_sector;
    uint64_t due = add_sat(uam_device_now(d->dev), add_sat(d->per_request, each));
    if (d->n && due < req_at(d, d->n - 1)->due)
        due = req_at(d, d->n - 1)->due;
    r->write = write;
    r->tag = tag;
    r->sectors = sectors;
    r->lba = lba;
    r->due = due;
    if (write)
        memcpy(r->data, data, len);
    if (!d->n++)
        uam_clock_arm(uam_device_clock(d->dev), &d->t, due);
    return UAM_OK;
}

uam_status uam_media_read(uam_media *m, uint32_t tag, uint64_t lba, uint32_t sectors)
{
    uam_drive *d = m->d;
    const uam_status st = check(d, lba, sectors, false);
    if (st != UAM_OK)
        return st;
    return at_once(d) ? finish_read(d, tag, lba, sectors)
                      : enqueue(d, tag, lba, NULL, sectors, false);
}

uam_status uam_media_write(uam_media *m, uint32_t tag, uint64_t lba, const void *data,
                           uint32_t sectors)
{
    uam_drive *d = m->d;
    const uam_status st = check(d, lba, sectors, true);
    if (st != UAM_OK)
        return st;
    if (!at_once(d))
        return enqueue(d, tag, lba, data, sectors, true);
    d->done(d->ctx, tag, uam_blockdev_write(d->now, lba, data, sectors), NULL, 0);
    return UAM_OK;
}

void uam_media_cancel(uam_media *m)
{
    if (!m->d)
        return;
    timer_off(m->d);
    m->d->n = 0;
}

unsigned uam_media_waiting(const uam_media *m) { return m->d ? m->d->n : 0; }

const char *uam_device_media_waits_(const uam_device *dev)
{
    for (const uam_drive *d = dev->brick.machine->drives; d; d = d->next)
        if (d->dev == dev && d->n)
            return d->name;
    return NULL;
}

bool uam_device_has_media_(const uam_device *dev)
{
    for (const uam_drive *d = dev->brick.machine->drives; d; d = d->next)
        if (d->dev == dev)
            return true;
    return false;
}

/* ---- the change ------------------------------------------------------------------------------- */

static uam_drive *of_change(const uam_change *c)
{
    return UAM_CONTAINER_OF((uam_change *)(uintptr_t)c, uam_drive, chg);
}

static const char *medium_name(const uam_change *c, uint32_t k)
{
    const uam_drive *d = of_change(c);
    return k && k <= d->n_media ? d->media[k - 1]->backend.brick.name : NULL;
}

static void make(uam_change *c, uint32_t k)
{
    uam_drive *d = of_change(c);
    if (!c->pending)
        c->want = 0;   /* (nothing left of a request made: a drive at rest saves nothing) */
    if (k == d->in)
        return;
    uam_machine_touch_(machine_of(d));
    set_in(d, 0);
    timer_off(d);
    while (d->n)   /* (a request made by the callback is refused: nothing is in) */
        d->done(d->ctx, req_pop(d)->tag, UAM_ERR_FAULT, NULL, 0);
    set_in(d, k);
    if (d->changed && !uam_brick_parked(&d->dev->brick))
        d->changed(d->ctx, d->now);
}

static const uam_change_ops drive_change_ops = {
    .cls = UAM_CHANGE_DRIVE, .item = "medium", .items = "media",
    .at_power_on = "uam_media_declare", .name = medium_name, .make = make,
};

/* A change to bd (NULL: none) may be asked of d: its index in *k. */
static bool wanted(const uam_drive *d, const uam_blockdev *bd, uint32_t *k)
{
    *k = 0;
    if (!d || !bd || (*k = index_of(d, bd)))
        return d != NULL;
    uam_change_unknown(&d->chg, bd->backend.brick.name);
    return false;
}

uam_status uam_media_request(uam_media *m, uam_blockdev *bd, uint64_t when)
{
    uint32_t k;
    return wanted(m->d, bd, &k) ? uam_change_request(&m->d->chg, k, when) : UAM_ERR_INVALID;
}

uam_status uam_media_change(uam_media *m, uam_blockdev *bd)
{
    uint32_t k;
    return wanted(m->d, bd, &k) ? uam_change_outside(&m->d->chg, k) : UAM_ERR_INVALID;
}

/* ---- building --------------------------------------------------------------------------------- */

static bool drive_name_ok(const char *s)
{
    if (!s || !*s)
        return false;
    for (; *s; s++)   /* a brick's (brick.h) but for '.', which ends the device's */
        if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-'))
            return false;
    return true;
}

void uam_media_init(uam_media *m, uam_device *dev, const char *drive, uint32_t sector_size,
                    uam_media_done done, uam_media_changed changed, void *ctx)
{
    m->d = NULL;
    uam_machine *mach = dev ? dev->brick.machine : NULL;
    char name[UAM_NAME_MAX];
    const char *why = !mach ? "its device is placed in no machine"
                      : mach->world->phase != UAM_SEAL_OPEN ? "the world is sealed"
                      : !drive_name_ok(drive) ? "a drive's name is [a-z0-9_-]+"
                      : (size_t)snprintf(name, sizeof(name), "%s.%s", dev->brick.name, drive)
                        >= sizeof(name) ? "the names are too long together"
                      : uam_machine_find_media(mach, name) ? "its device has one of that name"
                      : !sector_size ? "sectors of 0 bytes" : !done ? "no `done`" : NULL;
    uam_drive *d = why ? NULL : calloc(1, sizeof(*d));
    if (!d || !(d->name = strdup(name))) {
        uam_log(UAM_LOG_ERROR, "machine", "making the drive \"%s\" of %s: %s", drive ? drive : "",
                dev ? dev->brick.name : "no device", why ? why : "out of memory");
        free(d);
        return;
    }
    d->pub = m;
    d->dev = dev;
    d->mark = MARK;
    for (const uam_drive *o = mach->drives; o; o = o->next)
        d->mark += o->dev == dev;
    d->sector_size = sector_size;
    d->done = done;
    d->changed = changed;
    d->ctx = ctx;
    uam_timer_init(&d->t, req_fire, d);
    uam_change_init(&d->chg, mach, &drive_change_ops, d->name);
    uam_drive **at = &mach->drives;
    while (*at)
        at = &(*at)->next;
    *at = d;
    m->d = d;
}

void uam_media_set_latency(uam_media *m, uint64_t per_request, uint64_t per_sector)
{
    uam_drive *d = m->d;
    if (!d)
        return;
    if (machine_of(d)->world->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: setting its latency: the world is sealed", d->name);
        return;
    }
    d->per_request = per_request;
    d->per_sector = per_sector;
}

static uint32_t hash_name(uint32_t h, const char *s)
{
    do   /* its end too */
        h = (h ^ (uint8_t)*s) * UINT32_C(0x01000193);
    while (*s++);
    return h;
}

uam_status uam_media_declare(uam_media *m, uam_blockdev *bd, bool initial)
{
    uam_drive *d = m->d;
    if (!d || !bd) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: declaring %s: %s is missing",
                d ? d->name : "a drive", bd ? bd->backend.brick.name : "?",
                d ? "the store" : "the drive");
        return UAM_ERR_INVALID;
    }
    const char *name = bd->backend.brick.name;
    if (machine_of(d)->world->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: declaring %s: the world is sealed", d->name, name);
        return UAM_ERR_SEALED;
    }
    char why[200], path[160];
    why[0] = 0;
    if (bd->backend.world != machine_of(d)->world)
        snprintf(why, sizeof(why), "is a store of another world");
    else if (bd->backend.taker)
        snprintf(why, sizeof(why), "is taken by %s already",
                 uam_brick_path(bd->backend.taker, path, sizeof(path)));
    else if (bd->sector_size != d->sector_size)
        snprintf(why, sizeof(why), "has sectors of %u bytes, the drive of %u",
                 (unsigned)bd->sector_size, (unsigned)d->sector_size);
    else if (initial && d->in)
        snprintf(why, sizeof(why), "cannot be in at power-on: %.120s is",
                 d->now->backend.brick.name);
    if (why[0]) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s %s", d->name, name, why);
        return UAM_ERR_INVALID;
    }
    uam_blockdev **v = realloc(d->media, sizeof(*v) * (d->n_media + 1));
    if (v)
        d->media = v;
    const uam_status st = v ? uam_backend_take(&bd->backend, &d->dev->brick) : UAM_ERR_NOMEM;
    if (st != UAM_OK) {
        if (v)
            uam_backend_take(&bd->backend, NULL);
        uam_log(UAM_LOG_ERROR, "machine", "%s: declaring %s: out of memory", d->name, name);
        return st;
    }
    d->names = hash_name(d->names, name);
    d->media[d->n_media++] = bd;
    if (initial)
        set_in(d, d->n_media);
    return UAM_OK;
}

void uam_machine_drives_free(uam_machine *m)
{
    for (uam_drive *d = m->drives, *next; d; d = next) {
        next = d->next;
        uam_change_fini(&d->chg);   /* (its requests' timer is off: uam_machine_destroy) */
        for (uint32_t k = 0; k < d->n_media; k++)
            uam_backend_take(&d->media[k]->backend, NULL);   /* the world closes it later */
        for (uint32_t i = 0; i < d->cap; i++)
            free(d->q[i].data);
        free(d->q);
        free(d->buf);
        free(d->media);
        free(d->name);
        free(d);
    }
    m->drives = NULL;
}

/* ---- state -------------------------------------------------------------------------------------- */

/* A drive whose state may be its medium's alone, which may be nothing (a read-only store's, or no
 * medium at all). A reader tells it from a marked one by the first word. */
static bool may_be_bare(const uam_drive *d) { return d->n_media <= 1; }

/* Nothing to say but that: the medium is in, if there is one, and nothing asked for. */
static bool at_rest(const uam_drive *d)
{
    return may_be_bare(d) && d->in == d->n_media && !d->chg.pending && !d->n;
}

void uam_media_save(uam_media *m, uam_state_writer *w)
{
    const uam_drive *d = m->d;
    if (!d)
        return;
    if (!at_rest(d)) {
        uam_state_put_u32(w, d->mark);
        uam_state_put_u32(w, d->n_media);
        uam_state_put_u32(w, d->names);
        uam_state_put_u32(w, d->in);
        uam_change_save(&d->chg, w);
        uam_state_put_timer(w, &d->t);
        uam_state_put_u32(w, d->n);
        for (uint32_t i = 0; i < d->n; i++) {
            const drive_req *r = req_at(d, i);
            uam_state_put_bool(w, r->write);
            uam_state_put_u32(w, r->tag);
            uam_state_put_u64(w, r->lba);
            uam_state_put_u32(w, r->sectors);
            uam_state_put_u64(w, r->due);
            if (r->write)
                uam_state_put_bytes(w, r->data, (size_t)r->sectors * d->sector_size);
        }
    }
    for (uint32_t k = 0; k < d->n_media; k++)
        uam_blockdev_save(d->media[k], w);
}

/* The next request of a record. false: the reader failed. */
static bool restore_req(uam_drive *d, uam_state_reader *r)
{
    const bool write = uam_state_get_bool(r);
    const uint32_t tag = uam_state_get_u32(r);
    const uint64_t lba = uam_state_get_u64(r);
    const uint32_t sectors = uam_state_get_u32(r);
    const uint64_t due = uam_state_get_u64(r);
    size_t len = 0;
    const uint8_t *data = write ? uam_state_get_ref(r, &len) : NULL;
    if (!uam_state_ok(r))
        return false;
    if (check(d, lba, sectors, write) != UAM_OK
        || (write && len != (size_t)sectors * d->sector_size)
        || (d->n && due < req_at(d, d->n - 1)->due)) {
        uam_state_fail(r, "%s: a request that does not fit its medium", d->name);
        return false;
    }
    drive_req *q = req_new(d);
    if (!q || !room(&q->data, &q->cap, len)) {
        uam_state_fail(r, "%s: out of memory", d->name);
        return false;
    }
    q->write = write;
    q->tag = tag;
    q->lba = lba;
    q->sectors = sectors;
    q->due = due;
    if (write)
        memcpy(q->data, data, len);
    d->n++;
    return true;
}

static void restore_marked(uam_drive *d, uam_state_reader *r)
{
    uam_state_expect_u32(r, d->mark, "a drive's state");
    uam_state_expect_u32(r, d->n_media, "media");
    uam_state_expect_u32(r, d->names, "the names of the media");
    const uint32_t in = uam_state_get_u32(r);
    if (uam_state_ok(r) && in > d->n_media)
        uam_state_fail(r, "medium %u of %u", (unsigned)in, (unsigned)d->n_media);
    uam_change_restore(&d->chg, r, d->n_media);
    uam_state_get_timer(r, &d->t);
    const uint32_t n = uam_state_get_u32(r);
    if (!uam_state_ok(r))
        return;
    set_in(d, in);
    for (uint32_t i = 0; i < n; i++)
        if (!restore_req(d, r))
            return;
}

void uam_media_restore(uam_media *m, uam_state_reader *r)
{
    uam_drive *d = m->d;
    if (!d || !uam_state_ok(r))
        return;
    timer_off(d);
    d->n = 0;
    if (!may_be_bare(d) || uam_state_peek_u32_(r) == d->mark) {
        restore_marked(d, r);
    } else {
        uam_change_forget(&d->chg);   /* asked of the run that is undone */
        uam_clock_cancel(&machine_of(d)->clock, &d->chg.t);
        d->chg.pending = false;
        d->chg.want = 0;
        set_in(d, d->n_media);
    }
    for (uint32_t k = 0; k < d->n_media; k++)
        uam_blockdev_load(d->media[k], r);
}

/* ---- for tools ---------------------------------------------------------------------------------- */

uam_blockdev *uam_media_now(const uam_media *m) { return m->d ? m->d->now : NULL; }

const char *uam_media_name(const uam_media *m) { return m->d ? m->d->name : ""; }

unsigned uam_media_count(const uam_media *m) { return m->d ? m->d->n_media : 0; }

uam_blockdev *uam_media_at(const uam_media *m, unsigned i)
{
    return m->d && i < m->d->n_media ? m->d->media[i] : NULL;
}

uam_blockdev *uam_media_find(const uam_media *m, const char *name)
{
    return m->d ? medium(m->d, uam_change_find(&m->d->chg, name)) : NULL;
}

bool uam_media_pending(const uam_media *m, uam_blockdev **bd, uint64_t *when)
{
    const uam_drive *d = m->d;
    if (!d || !d->chg.pending)
        return false;
    if (bd)
        *bd = medium(d, d->chg.want);
    if (when)
        *when = d->chg.t.when;
    return true;
}

bool uam_media_asked(const uam_media *m, uam_blockdev **bd, uint64_t *when)
{
    uint32_t k;
    if (!m->d || !uam_change_asked(&m->d->chg, &k, when))
        return false;
    if (bd)
        *bd = medium(m->d, k);
    return true;
}

uam_media *uam_machine_next_media(uam_machine *m, const uam_media *after)
{
    const uam_drive *d = after ? after->d->next : m->drives;
    return d ? d->pub : NULL;
}

uam_media *uam_machine_find_media(uam_machine *m, const char *name)
{
    for (const uam_drive *d = m->drives; d && name; d = d->next)
        if (!strcmp(d->name, name))
            return d->pub;
    return NULL;
}
