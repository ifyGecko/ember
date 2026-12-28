/*
 * devices/gfx_capture.c - A 3D device's calls to a stream of the world (uam/dev/gfx_capture.h).
 */
#include "uam/dev/gfx_capture.h"

static bool to_sink(void *ctx, const void *bytes, size_t n) { return uam_gfx_sink_write(ctx, bytes, n); }

static void flush(void *ctx) { uam_gfx_sink_flush(ctx); }

static bool peek(void *ctx, uint64_t addr, void *buf, size_t n)
{
    return uam_space_peek_bytes(((uam_gfx_sink *)ctx)->space, addr, buf, n) == UAM_OK;
}

static void failed(void *ctx)
{
    uam_log(UAM_LOG_WARN, "gfx", "/%s: out of memory (the stream ends here)",
            ((uam_gfx_sink *)ctx)->backend.brick.name);
}

static void ended(void *ctx)
{
    uam_gfx_sink *k = ctx;
    uam_backend_take(&k->backend, NULL);
    k->space = NULL;
}

uam_status uam_gfx_capture_to(uam_gfx *g, uam_device *dev, uam_space *space, uam_gfx_sink *sink)
{
    if (!g || !dev || !space || !sink)
        return UAM_ERR_INVALID;
    if (uam_backend_taker(&sink->backend)) {
        uam_log(UAM_LOG_ERROR, "gfx", "the stream /%s is taken by %s already (a stream a device)",
                uam_brick_name(&sink->backend.brick), uam_brick_name(uam_backend_taker(&sink->backend)));
        return UAM_ERR_INVALID;
    }
    uam_backend_take(&sink->backend, &dev->brick);
    sink->space = space;
    const uam_status st = uam_gfx_capture_begin(g, &(uam_gfx_capture){ .write = to_sink,
        .flush = flush, .peek = peek, .failed = failed, .ended = ended, .ctx = sink });
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "gfx", "/%s: %s", sink->backend.brick.name, uam_status_str(st));
        ended(sink);
    }
    return st;
}
