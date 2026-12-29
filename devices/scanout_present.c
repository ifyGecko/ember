/*
 * devices/scanout_present.c - The scan-out presenter (uam/dev/scanout.h): an observing
 * instrument that reads the surface a display shows, on a passive timer (clock.h), and presents
 * it to a video stream (video.h), stamped with the timer's tick.
 *
 * Its callback changes nothing of the guest, as a passive timer's must not. The surface is read by
 * a library context of its own (uam_gfx_read) through debug reads of memory: a device's context
 * keeps its counts, and no DMA observer is told. It holds nothing a snapshot keeps.
 */
#include <stdlib.h>

#include "uam/clock.h"
#include "uam/dev/scanout.h"
#include "uam/machine.h"

typedef struct presenter {
    uam_instrument i;   /* first member */
    uam_space     *space;
    uam_scanout_fn shown;
    void          *ctx;
    uam_video     *video;
    uam_gfx       *gfx;
    uam_timer      t;
    uint64_t       period;
    uint32_t      *rgb;
    size_t         room;   /* pixels rgb has room for */
    uint64_t       skipped;
} presenter;

static presenter *of_brick(uam_brick *b) { return (presenter *)(void *)b; }

/* n bytes of memory, as a debugger reads them. false: some are not RAM or ROM (a device's read
 * could be another machine's, or change something). */
static bool peek(void *ctx, uint64_t addr, void *buf, size_t n)
{
    const presenter *p = ctx;
    uint8_t *out = buf;
    while (n) {
        unsigned size = 8;
        while (size > n || addr % size)
            size /= 2;
        const uam_region *r = uam_space_find(p->space, addr);
        uint64_t v;
        if (!r || uam_region_info_of(r).kind == UAM_REGION_MMIO
            || uam_space_read(p->space, addr, size, UAM_ACC_LE | UAM_ACC_DEBUG, &v) != UAM_OK)
            return false;
        for (unsigned i = 0; i < size; i++)
            *out++ = (uint8_t)(v >> 8 * i);
        addr += size;
        n -= size;
    }
    return true;
}

static bool no_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx; (void)addr; (void)buf; (void)n;
    return false;
}

/* The surface shown into p->rgb. */
static bool take(presenter *p, uam_gfx_surface *s)
{
    if (!p->shown(p->ctx, s) || !s->w || !s->h || s->w > UAM_SCANOUT_MAX_DIM
        || s->h > UAM_SCANOUT_MAX_DIM || s->format == UAM_GFX_D16 || s->format == UAM_GFX_D24S8)
        return false;
    const size_t need = (size_t)s->w * s->h;
    if (need > p->room) {
        uint32_t *rgb = realloc(p->rgb, need * sizeof(uint32_t));
        if (!rgb)
            return false;
        p->rgb = rgb;
        p->room = need;
    }
    const uam_status st = uam_gfx_read(p->gfx, s, NULL, p->rgb, s->w * sizeof(uint32_t));
    return st == UAM_OK || st == UAM_ERR_FAULT;     /* what cannot be read is black */
}

static void present(void *ctx)
{
    presenter *p = ctx;
    uam_gfx_surface s = { 0 };
    if (!take(p, &s)) {
        p->skipped++;
        return;
    }
    uam_video_frame(p->video, p->t.when, s.w, s.h, UAM_PIXEL_XRGB8888, p->rgb,
                    s.w * sizeof(uint32_t));
}

static void presenter_destroy(uam_brick *b)
{
    presenter *p = of_brick(b);
    uam_clock_cancel_passive(uam_machine_clock(b->machine), &p->t);
    if (p->video && uam_backend_taker(&p->video->backend) == b)
        uam_backend_take(&p->video->backend, NULL);
    uam_gfx_destroy(p->gfx);
    free(p->rgb);
}

static const uam_instrument_ops presenter_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "scanout-presenter",
               .destroy = presenter_destroy },
};

uam_instrument *uam_scanout_presenter_create(uam_machine *m, const char *name, uam_space *space,
                                             uam_scanout_fn shown, void *ctx, uam_video *video,
                                             uint64_t period)
{
    const char *nm = name ? name : "scanout-presenter";
    if (m && !space)
        space = uam_machine_space(m);
    if (!m || !space || uam_space_brick(space)->machine != m || !shown || !video || !period) {
        uam_log(UAM_LOG_ERROR, "scanout-presenter", "%s: needs a machine, a space of it, a "
                "callback, a video stream and a period of at least one tick", nm);
        return NULL;
    }
    if (uam_backend_taker(&video->backend)) {
        /* two presenters on one stream would interleave in the host's order (threads) */
        uam_log(UAM_LOG_ERROR, "scanout-presenter", "%s: the video stream /%s is taken by %s "
                "already (a stream a presenter)", nm, uam_brick_name(&video->backend.brick),
                uam_brick_name(uam_backend_taker(&video->backend)));
        return NULL;
    }
    presenter *p = uam_instrument_new(m, nm, sizeof(*p), &presenter_ops, NULL);
    if (!p)
        return NULL;
    p->space = space;
    p->shown = shown;
    p->ctx = ctx;
    p->video = video;
    p->period = period;
    uam_timer_init(&p->t, present, p);
    if (!(p->gfx = uam_gfx_create(&(uam_gfx_mem){ peek, no_write, p }))) {
        uam_log(UAM_LOG_ERROR, "scanout-presenter", "%s: out of memory", nm);
        uam_instrument_remove(&p->i);
        return NULL;
    }
    if (uam_clock_arm_passive(uam_machine_clock(m), &p->t, period) != UAM_OK) {
        uam_instrument_remove(&p->i);
        return NULL;
    }
    uam_backend_take(&video->backend, &p->i.brick);
    return &p->i;
}

uint64_t uam_scanout_presenter_skipped(const uam_instrument *i)
{
    return i && i->brick.type == &presenter_ops.brick ? ((const presenter *)(const void *)i)->skipped
                                                      : 0;
}
