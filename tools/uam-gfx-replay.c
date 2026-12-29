/*
 * uam-gfx-replay - Draw a stream of 3D calls (uam-run --gfx file:PATH or pipe:PATH; uam/gfx_stream.h)
 * with the reference rasteriser: the frames the run showed, to the bit.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx_stream.h"
#include "uam/video.h"

static const char usage[] =
    "usage: uam-gfx-replay [options] FILE\n"
    "  FILE              a stream (uam-run --gfx file:FILE), or a FIFO being written; -: stdin\n"
    "  --ppm PREFIX      each frame as a picture, PREFIX000000.ppm on\n"
    "  --max-memory N    refuse a stream that describes more than N MiB (1024)\n"
    "A line a frame: its number, its time on the machine's clock, its size, the digest of its\n"
    "pixels (that of uam-run --video). Exit: 0 the whole stream was drawn, 1 it is not one, or\n"
    "ends early (the frames before that are drawn), 2 usage.\n";

typedef struct replay {
    uam_gfx    *g;
    const char *ppm;
    uint64_t    frames, clears, draws, samples;
    bool        bad;
} replay;

static void on_clear(void *ctx, const uam_gfx_state *s, unsigned what, const float rgba[4],
                     uint32_t zs)
{
    replay *r = ctx;
    uam_gfx_clear(r->g, s, what, rgba, zs);
    r->clears++;
}

static void on_draw(void *ctx, const uam_gfx_state *s, const uam_gfx_program *vp,
                    const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    replay *r = ctx;
    uam_gfx_counts n;
    uam_gfx_draw(r->g, s, vp, fp, k, d, &n);
    r->draws++;
    r->samples += n.samples;
}

static bool write_ppm(const replay *r, const uam_gfx_surface *s, const uint32_t *px)
{
    char path[4096];
    if (snprintf(path, sizeof path, "%s%06llu.ppm", r->ppm, (unsigned long long)r->frames)
        >= (int)sizeof path)
        return false;
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "uam-gfx-replay: cannot open %s: %s\n", path, strerror(errno));
        return false;
    }
    fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
    for (size_t i = 0; i < (size_t)s->w * s->h; i++) {
        const uint8_t rgb[3] = { (uint8_t)(px[i] >> 16), (uint8_t)(px[i] >> 8), (uint8_t)px[i] };
        fwrite(rgb, 1, sizeof rgb, f);
    }
    const bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

static void on_present(void *ctx, uint64_t time, const uam_gfx_surface *s)
{
    replay *r = ctx;
    uint32_t *px = calloc((size_t)s->w * s->h, sizeof *px);
    if (!px) {
        fprintf(stderr, "uam-gfx-replay: out of memory\n");
        r->bad = true;
        return;
    }
    uam_gfx_read(r->g, s, NULL, px, (size_t)s->w * 4);      /* what is in no memory is black */
    printf("frame %llu: time %llu, %u x %u, digest 0x%016llx\n", (unsigned long long)r->frames,
           (unsigned long long)time, s->w, s->h, (unsigned long long)uam_video_frame_digest(s->w, s->h,
           UAM_PIXEL_XRGB8888, px, (size_t)s->w * 4));
    fflush(stdout);
    if (r->ppm && !write_ppm(r, s, px))
        r->bad = true;
    free(px);
    r->frames++;
}

int main(int argc, char **argv)
{
    replay r = { 0 };
    const char *path = NULL;
    unsigned long long mib = 1024;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        char *end = NULL;
        if (!strcmp(a, "--ppm") && v) {
            r.ppm = v;
            i++;
        } else if (!strcmp(a, "--max-memory") && v) {
            mib = strtoull(v, &end, 10);
            if (!*v || *end || !mib || mib > 1 << 24) {
                fprintf(stderr, "uam-gfx-replay: --max-memory %s: a number of MiB\n", v);
                return 2;
            }
            i++;
        } else if (!strcmp(a, "--help")) {
            fputs(usage, stdout);
            return 0;
        } else if ((a[0] == '-' && a[1]) || path) {
            fputs(usage, stderr);
            return 2;
        } else {
            path = a;
        }
    }
    if (!path) {
        fputs(usage, stderr);
        return 2;
    }
    FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    if (!f) {
        fprintf(stderr, "uam-gfx-replay: cannot open %s: %s\n", path, strerror(errno));
        return 1;
    }
    uam_gfx_reader *rd = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = &r, .clear = on_clear,
        .draw = on_draw, .present = on_present, .max_memory = mib << 20 });
    const uam_gfx_mem mem = rd ? uam_gfx_reader_mem(rd) : (uam_gfx_mem){ 0 };
    if (!rd || !(r.g = uam_gfx_create(&mem))) {
        fprintf(stderr, "uam-gfx-replay: out of memory\n");
        return 1;
    }
    static uint8_t buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) && uam_gfx_reader_feed(rd, buf, n) == UAM_OK)
        ;
    const char *why = uam_gfx_reader_error(rd);
    if (why)
        fprintf(stderr, "uam-gfx-replay: %s: record %llu: %s\n", path,
                (unsigned long long)uam_gfx_reader_records(rd), why);
    else if (ferror(f))
        fprintf(stderr, "uam-gfx-replay: %s: %s\n", path, strerror(errno));
    else if (!uam_gfx_reader_ended(rd))
        fprintf(stderr, "uam-gfx-replay: %s: the stream ends early\n", path);
    if (uam_gfx_reader_unknown(rd))
        fprintf(stderr, "uam-gfx-replay: %llu bytes were read that the stream never gave\n",
                (unsigned long long)uam_gfx_reader_unknown(rd));
    printf("%llu frames, %llu clears, %llu draws, %llu samples, %llu records%s\n",
           (unsigned long long)r.frames, (unsigned long long)r.clears, (unsigned long long)r.draws,
           (unsigned long long)r.samples, (unsigned long long)uam_gfx_reader_records(rd),
           uam_gfx_reader_flags(rd) & UAM_GFX_STREAM_ONLY ? ", from a run that drew nothing" : "");
    const bool ok = !r.bad && uam_gfx_reader_ended(rd);
    uam_gfx_destroy(r.g);
    uam_gfx_reader_destroy(rd);
    if (f != stdin)
        fclose(f);
    return ok ? 0 : 1;
}
