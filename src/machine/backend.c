/*
 * backend.c - Backends as bricks of the world (uam/backend.h): opening one under a name,
 * the world's list of them, taking, liveness, stores, closing; stream input and its
 * observers; a video stream's frames (uam/video.h), an audio stream's chunks (uam/audio.h), a
 * stream of 3D calls (uam/gfx_sink.h).
 *
 * A backend is one allocation: the instance its implementation asked for, then its name.
 * The world links it into its own bricks (after its runner, if placed before) and closes
 * what is left, the last opened first, once its machines are gone.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/backend.h"
#include "uam/blockdev.h"
#include "uam/audio.h"
#include "uam/chardev.h"
#include "uam/gfx_sink.h"
#include "uam/input.h"
#include "uam/machine_core.h"
#include "uam/netdev.h"
#include "uam/video.h"

static const char *class_name(uam_backend_class cls)
{
    switch (cls) {
    case UAM_BACKEND_CHARDEV:  return "chardev";
    case UAM_BACKEND_NETDEV:   return "netdev";
    case UAM_BACKEND_BLOCKDEV: return "blockdev";
    case UAM_BACKEND_VIDEO:    return "video";
    case UAM_BACKEND_AUDIO:    return "audio";
    case UAM_BACKEND_INPUT:    return "input";
    case UAM_BACKEND_GFX:      return "gfx";
    }
    return "backend";
}

/* The world's own brick called `name`, or NULL. */
static uam_brick *own_find(const uam_world *w, const char *name)
{
    for (uam_brick *b = w->own; b; b = b->next)
        if (!strcmp(b->name, name))
            return b;
    return NULL;
}

/* `size` bytes, zeroed, then the name; placed in w's own bricks. */
static uam_backend *backend_new(uam_world *w, const char *name, size_t size,
                                const uam_backend_ops *ops, uam_backend_class cls)
{
    const char *type = ops && ops->brick.type ? ops->brick.type : class_name(cls);
    if (!w || !ops || ops->brick.kind != UAM_KIND_BACKEND || size < sizeof(uam_backend)) {
        uam_log(UAM_LOG_ERROR, "world", "opening backend \"%s\" (%s): %s", name ? name : "",
                type, !w ? "no world" : "the ops are not a backend's");
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "world", "opening backend \"%s\" (%s): a name is [a-z0-9_.-]+",
                name ? name : "", type);
        return NULL;
    }
    const uam_brick *had = own_find(w, name);
    if (had) {
        uam_log(UAM_LOG_ERROR, "world", "opening backend \"%s\" (%s): the world has \"/%s\" "
                "(%s) already", name, type, had->name, had->type->type);
        return NULL;
    }
    const size_t nlen = strlen(name) + 1;
    uam_backend *b = calloc(1, size + nlen);
    if (!b) {
        uam_log(UAM_LOG_ERROR, "world", "opening backend \"%s\" (%s): out of memory", name, type);
        return NULL;
    }
    char *nm = (char *)b + size;
    memcpy(nm, name, nlen);
    b->brick = (uam_brick){ .type = &ops->brick, .name = nm };
    b->world = w;
    b->cls = cls;
    uam_world_own_add(w, &b->brick);
    return b;
}

void *uam_chardev_new(uam_world *w, const char *name, size_t size, const uam_chardev_ops *ops)
{
    if (size < sizeof(uam_chardev))
        size = sizeof(uam_chardev);
    uam_chardev *cd = (uam_chardev *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                                 UAM_BACKEND_CHARDEV);
    if (cd)
        cd->ops = ops;
    return cd;
}

void *uam_netdev_new(uam_world *w, const char *name, size_t size, const uam_netdev_ops *ops)
{
    if (size < sizeof(uam_netdev))
        size = sizeof(uam_netdev);
    uam_netdev *nd = (uam_netdev *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                               UAM_BACKEND_NETDEV);
    if (nd) {
        nd->ops = ops;
        nd->link_up = true;
    }
    return nd;
}

void *uam_blockdev_new(uam_world *w, const char *name, size_t size, const uam_blockdev_ops *ops,
                       uam_store_mode mode)
{
    if (size < sizeof(uam_blockdev))
        size = sizeof(uam_blockdev);
    uam_blockdev *bd = (uam_blockdev *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                                   UAM_BACKEND_BLOCKDEV);
    if (bd) {
        bd->ops = ops;
        bd->backend.mode = mode;
    }
    return bd;
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24
         | (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 | (uint64_t)p[6] << 48
         | (uint64_t)p[7] << 56;
}

/* One 64-bit word into a digest. */
static uint64_t digest_word(uint64_t h, uint64_t v)
{
    h = (h ^ v) * UINT64_C(0x9E3779B97F4A7C15);
    return h ^ h >> 29;
}

uam_status uam_blockdev_identity(uam_blockdev *bd, uint64_t *digest)
{
    if (!bd || !digest)
        return UAM_ERR_INVALID;
    if (!bd->has_identity) {
        if (!bd->ops->read_image)
            return UAM_ERR_ILLEGAL;
        const uint32_t ss = bd->sector_size;
        const uint32_t per = ss < (1u << 20) ? (1u << 20) / ss : 1;
        uint8_t *buf = malloc((size_t)per * ss);
        if (!buf)
            return UAM_ERR_NOMEM;
        uint64_t h = 0;
        for (uint64_t s = 0; s < bd->sectors;) {
            const uint32_t n = bd->sectors - s < per ? (uint32_t)(bd->sectors - s) : per;
            const uam_status st = bd->ops->read_image(bd, s, buf, n);
            if (st != UAM_OK) {
                free(buf);
                return st;
            }
            /* little-endian words, the last one's missing bytes 0: a digest every host gives */
            const size_t len = (size_t)n * ss;
            size_t i = 0;
            for (; i + 8 <= len; i += 8)
                h = digest_word(h, le64(buf + i));
            if (i < len) {
                uint8_t last[8] = { 0 };
                memcpy(last, buf + i, len - i);
                h = digest_word(h, le64(last));
            }
            s += n;
        }
        free(buf);
        bd->identity = digest_word(h, bd->sectors * ss);
        bd->has_identity = true;
    }
    *digest = bd->identity;
    return UAM_OK;
}

void *uam_video_new(uam_world *w, const char *name, size_t size, const uam_video_ops *ops)
{
    if (size < sizeof(uam_video))
        size = sizeof(uam_video);
    uam_video *v = (uam_video *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                            UAM_BACKEND_VIDEO);
    if (v)
        v->ops = ops;
    return v;
}

void *uam_audio_new(uam_world *w, const char *name, size_t size, const uam_audio_ops *ops)
{
    if (size < sizeof(uam_audio))
        size = sizeof(uam_audio);
    uam_audio *a = (uam_audio *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                            UAM_BACKEND_AUDIO);
    if (a)
        a->ops = ops;
    return a;
}

void *uam_input_new(uam_world *w, const char *name, size_t size, const uam_input_ops *ops)
{
    if (size < sizeof(uam_input))
        size = sizeof(uam_input);
    uam_input *in = (uam_input *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                             UAM_BACKEND_INPUT);
    if (in)
        in->ops = ops;
    return in;
}

void *uam_gfx_sink_new(uam_world *w, const char *name, size_t size, const uam_gfx_sink_ops *ops)
{
    if (size < sizeof(uam_gfx_sink))
        size = sizeof(uam_gfx_sink);
    uam_gfx_sink *k = (uam_gfx_sink *)backend_new(w, name, size, ops ? &ops->backend : NULL,
                                                  UAM_BACKEND_GFX);
    if (k)
        k->ops = ops;
    return k;
}

/* ---- closing ----------------------------------------------------------------------------- */

static void netdev_fini(uam_netdev *nd)
{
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
}

void uam_backend_close(uam_backend *b)
{
    if (!b)
        return;
    uam_world_own_remove(b->world, &b->brick);
    uam_subs_free(&b->observers);
    switch (b->cls) {
    case UAM_BACKEND_CHARDEV:  uam_subs_free(&((uam_chardev *)(void *)b)->taps); break;
    case UAM_BACKEND_NETDEV:   netdev_fini((uam_netdev *)(void *)b); break;
    case UAM_BACKEND_BLOCKDEV: break;
    case UAM_BACKEND_VIDEO:    break;
    case UAM_BACKEND_AUDIO:    break;
    case UAM_BACKEND_INPUT:    uam_input_tool_gone_((uam_input *)(void *)b); break;
    case UAM_BACKEND_GFX:      break;
    }
    if (b->brick.type->destroy)
        b->brick.type->destroy(&b->brick);
    free(b);
}

void uam_world_backends_free(uam_world *w)
{
    for (;;) {
        uam_backend *last = NULL;
        for (uam_brick *b = w->own; b; b = b->next)
            if (b->type->kind == UAM_KIND_BACKEND)
                last = (uam_backend *)(void *)b;
        if (!last)
            return;
        uam_backend_close(last);
    }
}

/* ---- what it is ------------------------------------------------------------------------- */

uam_world *uam_backend_world(const uam_backend *b) { return b->world; }

uam_brick *uam_backend_taker(const uam_backend *b) { return b->taker; }

uam_status uam_backend_take(uam_backend *b, uam_brick *by)
{
    if (!b)
        return UAM_ERR_INVALID;
    b->taker = by;
    if (!by || !by->machine || b->cls != UAM_BACKEND_BLOCKDEV
        || b->mode != UAM_STORE_PERSISTENT)
        return UAM_OK;
    char what[256], path[160];
    snprintf(what, sizeof(what), "the store /%s (%s), taken by %s, writes through to its host "
             "file", b->brick.name, b->brick.type->type, uam_brick_path(by, path, sizeof(path)));
    return uam_machine_note_write_through(by->machine, what, "open it volatile (the default)");
}

bool uam_backend_live(const uam_backend *b)
{
    if (b->cls == UAM_BACKEND_BLOCKDEV || b->cls == UAM_BACKEND_VIDEO
        || b->cls == UAM_BACKEND_AUDIO || b->cls == UAM_BACKEND_GFX)
        return false;
    if (b->cls == UAM_BACKEND_CHARDEV && ((const uam_chardev *)(const void *)b)->held)
        return false;
    if (b->cls == UAM_BACKEND_INPUT && ((const uam_input *)(const void *)b)->held)
        return false;
    if ((b->gate && b->gate->replay) || (b->world && b->world->rec && uam_record_replays_(b)))
        return false;   /* replayed: its input is the log's (record.h) */
    const uam_backend_ops *ops = (const uam_backend_ops *)(const void *)b->brick.type;
    if (ops->brick.flags & UAM_BRICK_NONDETERMINISTIC)
        return true;
    return ops->live && ops->live(b);
}

bool uam_backend_is_store(const uam_backend *b) { return b->cls == UAM_BACKEND_BLOCKDEV; }

uam_store_mode uam_backend_store_mode(const uam_backend *b) { return b->mode; }

const char *uam_store_mode_name(uam_store_mode mode)
{
    switch (mode) {
    case UAM_STORE_READ_ONLY:  return "read-only";
    case UAM_STORE_VOLATILE:   return "volatile";
    case UAM_STORE_PERSISTENT: return "persistent";
    }
    return "?";
}

/* The brick whose seal op runs in the world of a frontend's backend: what took it. */
uam_brick *uam_backend_sealing(const uam_backend *b)
{
    return b && b->world ? b->world->sealing : NULL;
}

/* ---- stream input ------------------------------------------------------------------------ */

size_t uam_stream_input(uam_backend *b, uint64_t time, const void *data, size_t len)
{
    if (b->cls == UAM_BACKEND_INPUT)
        len = uam_input_valid_(data, len);   /* whole events, each of a kind */
    if (b->taker)   /* its queue is the taking machine's state */
        uam_machine_touch_(b->taker->machine);
    if (__builtin_expect(b->gate != NULL, 0) && !b->gate->entering)
        return uam_gate_input_(b, time, data, len);   /* record.h: kept, or dropped */
    switch (b->cls) {
    case UAM_BACKEND_CHARDEV:  return uam_chardev_enter_((uam_chardev *)(void *)b, time, data, len);
    case UAM_BACKEND_NETDEV:   return uam_netdev_enter_((uam_netdev *)(void *)b, time, data, len);
    case UAM_BACKEND_BLOCKDEV: break;
    case UAM_BACKEND_VIDEO:    break;
    case UAM_BACKEND_AUDIO:    break;
    case UAM_BACKEND_GFX:      break;
    case UAM_BACKEND_INPUT:    return uam_input_enter_((uam_input *)(void *)b, time, data, len);
    }
    return 0;
}

uint64_t uam_backend_now(const uam_backend *b)
{
    const uam_brick *by = b->taker;
    return by && by->machine ? uam_clock_now(uam_machine_clock(by->machine)) : 0;
}

void uam_stream_observe_(uam_backend *b, uint64_t time, const void *data, size_t len)
{
    for (uint32_t i = 0, n = uam_subs_begin(&b->observers); i < n; i++) {
        uam_sub e;
        if (uam_subs_at(&b->observers, i, &e))
            ((uam_stream_observer_fn)e.fn)(e.ctx, b, time, data, len);
    }
    uam_subs_end(&b->observers);
}

int uam_stream_add_observer(uam_backend *b, uam_stream_observer_fn fn, void *ctx)
{
    return b && fn && b->cls != UAM_BACKEND_BLOCKDEV && b->cls != UAM_BACKEND_VIDEO
           && b->cls != UAM_BACKEND_AUDIO && b->cls != UAM_BACKEND_GFX
           ? uam_subs_add(&b->observers, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_stream_remove_observer(uam_backend *b, int id)
{
    if (b)
        uam_subs_remove(&b->observers, id);
}

/* ---- video streams (uam/video.h) ---------------------------------------------------------- */

size_t uam_pixel_size(uam_pixel_format format)
{
    switch (format) {
    case UAM_PIXEL_XRGB8888: return 4;
    case UAM_PIXEL_RGB888:   return 3;
    }
    return 0;
}

uam_status uam_video_frame(uam_video *v, uint64_t time, unsigned w, unsigned h,
                           uam_pixel_format format, const void *pixels, size_t stride)
{
    const size_t px = uam_pixel_size(format);
    if (!v || !pixels || !px || !w || !h || w > UAM_VIDEO_MAX_DIM || h > UAM_VIDEO_MAX_DIM
        || stride < (size_t)w * px)
        return UAM_ERR_INVALID;
    const uam_video_frame_info f = { .time = time, .index = v->frames, .w = w, .h = h,
                                     .format = format, .pixels = pixels, .stride = stride };
    v->frames++;
    if (!v->ops->frame || !v->ops->frame(v, &f))
        v->dropped++;
    return UAM_OK;
}

uint64_t uam_video_frames(const uam_video *v) { return v ? v->frames : 0; }

uint64_t uam_video_dropped(const uam_video *v) { return v ? v->dropped : 0; }

/* ---- audio streams (uam/audio.h) ---------------------------------------------------------- */

size_t uam_sample_size(uam_sample_format format)
{
    switch (format) {
    case UAM_SAMPLE_S16: return 2;
    case UAM_SAMPLE_U8:  return 1;
    }
    return 0;
}

uam_status uam_audio_samples(uam_audio *a, uint64_t time, unsigned rate, unsigned channels,
                             uam_sample_format format, const void *data, size_t n)
{
    if (!a || !data || !uam_sample_size(format) || !n || n > UAM_AUDIO_MAX_FRAMES || !rate
        || rate > UAM_AUDIO_MAX_RATE || !channels || channels > UAM_AUDIO_MAX_CHANNELS)
        return UAM_ERR_INVALID;
    const uam_audio_chunk c = { .time = time, .index = a->chunks, .rate = rate,
                                .channels = channels, .format = format, .data = data,
                                .n = (uint32_t)n };
    a->chunks++;
    a->frames += n;
    if (!a->ops->chunk || !a->ops->chunk(a, &c))
        a->dropped++;
    return UAM_OK;
}

uint64_t uam_audio_chunks(const uam_audio *a) { return a ? a->chunks : 0; }

uint64_t uam_audio_dropped(const uam_audio *a) { return a ? a->dropped : 0; }

uint64_t uam_audio_frames(const uam_audio *a) { return a ? a->frames : 0; }

/* ---- streams of 3D calls (uam/gfx_sink.h) --------------------------------------------------- */

bool uam_gfx_sink_write(uam_gfx_sink *k, const void *bytes, size_t n)
{
    if (!k || k->closed)
        return false;
    if (n && !k->ops->write(k, bytes, n)) {
        k->closed = true;
        return false;
    }
    k->bytes += n;
    return true;
}

bool uam_gfx_sink_flush(uam_gfx_sink *k)
{
    if (!k || k->closed)
        return false;
    if (k->ops->flush && !k->ops->flush(k))
        k->closed = true;
    return !k->closed;
}
