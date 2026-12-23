/*
 * devices/vga_present.c - The VGA presenter (uam/dev/vga.h, REDESIGN 23.9): an observing
 * instrument that renders a VGA's display on a passive timer (clock.h) and presents each
 * rendering to a video stream (video.h), stamped with the timer's tick.
 *
 * Its callback reads the adapter (uam_vga_render) and hands the pixels to the sink: it
 * changes nothing of the guest, as a passive timer's must not. It holds nothing a snapshot
 * keeps (an observing instrument: in no brick list); after a restore the clock re-arms its
 * timer from the restored settled tick (uam_machine_settled).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/dev/vga.h"
#include "uam/machine.h"

/* The largest rendering taken (the VGA's widest and tallest modes fit with room). */
#define PRESENT_MAX 2048u

typedef struct presenter {
    uam_instrument i;   /* first member */
    uam_device    *vga;
    uam_video     *video;
    uam_timer      t;
    uint64_t       period;
    uint32_t      *rgb;   /* PRESENT_MAX x PRESENT_MAX, touched as far as a mode needs */
    uint64_t       skipped;
} presenter;

static presenter *of_brick(uam_brick *b) { return (presenter *)(void *)b; }

static void present(void *ctx)
{
    presenter *p = ctx;
    unsigned w = 0, h = 0;
    if (!uam_vga_render(p->vga, p->rgb, PRESENT_MAX, PRESENT_MAX, &w, &h) || !w || !h) {
        p->skipped++;   /* a mode it does not render: no frame */
        return;
    }
    uam_video_frame(p->video, p->t.when, w, h, UAM_PIXEL_XRGB8888, p->rgb,
                    (size_t)w * sizeof(uint32_t));
}

static void presenter_destroy(uam_brick *b)
{
    presenter *p = of_brick(b);
    uam_clock_cancel_passive(uam_machine_clock(b->machine), &p->t);
    if (p->video && uam_backend_taker(&p->video->backend) == b)
        uam_backend_take(&p->video->backend, NULL);
    free(p->rgb);
}

static const uam_instrument_ops presenter_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "vga-presenter",
               .destroy = presenter_destroy },
};

uam_instrument *uam_vga_presenter_create(uam_machine *m, const char *name, uam_device *vga,
                                         uam_video *video, uint64_t period)
{
    const char *nm = name ? name : "vga-presenter";
    if (!m || !vga || !video || !period || strcmp(vga->brick.type->type, "vga")
        || vga->brick.machine != m) {
        uam_log(UAM_LOG_ERROR, "vga-presenter", "%s: needs a machine, a VGA of it, a video "
                "stream and a period of at least one tick", nm);
        return NULL;
    }
    if (uam_backend_taker(&video->backend)) {
        /* two presenters on one stream would interleave in the host's order (threads) */
        uam_log(UAM_LOG_ERROR, "vga-presenter", "%s: the video stream /%s is taken by %s "
                "already (a stream a presenter)", nm, uam_brick_name(&video->backend.brick),
                uam_brick_name(uam_backend_taker(&video->backend)));
        return NULL;
    }
    presenter *p = uam_instrument_new(m, nm, sizeof(*p), &presenter_ops, NULL);
    if (!p)
        return NULL;
    p->vga = vga;
    p->video = video;
    p->period = period;
    uam_timer_init(&p->t, present, p);
    if (!(p->rgb = malloc((size_t)PRESENT_MAX * PRESENT_MAX * sizeof(uint32_t)))) {
        uam_log(UAM_LOG_ERROR, "vga-presenter", "%s: out of memory", nm);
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

uint64_t uam_vga_presenter_skipped(const uam_instrument *i)
{
    return i && i->brick.type == &presenter_ops.brick ? ((const presenter *)(const void *)i)->skipped
                                                      : 0;
}
