/*
 * tone.c - A sample-generating test device (tone.h).
 */
#include <string.h>

#include "uam/clock.h"
#include "uam/device.h"
#include "uam/state.h"

#include "tone.h"

typedef struct tone {
    uam_device dev;
    uam_audio *audio;
    uam_clock *clock;
    uam_timer  timer;
    /* registers */
    uint32_t   ctrl, rate, step, amp, mode, block, sample;
    /* the run */
    uint32_t   cur_rate;   /* the rate its timing counts in */
    uint64_t   base;       /* the time of its frame 0 */
    uint64_t   k;          /* its next chunk's first frame */
    uint32_t   phase;
    uint64_t   count;      /* frames made since reset */
    int16_t    s16[2 * TEST_TONE_MAX_BLOCK];
    uint8_t    u8[2 * TEST_TONE_MAX_BLOCK];
} tone;

/* Ticks from a run's start to its frame k: floor(k * hz / rate), without overflow. */
static uint64_t frame_ticks(const tone *t, uint64_t k)
{
    const uint64_t hz = uam_clock_hz(t->clock);
    return k / t->cur_rate * hz + k % t->cur_rate * hz / t->cur_rate;
}

static int16_t wave_at(const tone *t)
{
    switch (t->mode & 3) {
    case 0:  return (int16_t)(t->phase & 0x80000000u ? (int32_t)t->amp : -(int32_t)t->amp);
    case 1:  return (int16_t)((int32_t)(int16_t)(t->phase >> 16) * (int32_t)t->amp / 32768);
    default: return (int16_t)t->sample;
    }
}

/* The chunk due at the run's frame k: made from the registers as they are now, presented,
 * and the timer armed for the next. */
static void make_chunk(tone *t)
{
    uint64_t at = t->base + frame_ticks(t, t->k);
    if (t->rate != t->cur_rate) {   /* a new rate: the run's timing starts again here */
        t->cur_rate = t->rate;
        t->base = at;
        t->k = 0;
    }
    const unsigned n = t->block, ch = t->mode & 0x100 ? 2 : 1;
    const bool u8 = t->mode & 0x10;
    for (unsigned i = 0; i < n; i++) {
        const int16_t v = wave_at(t);
        const int16_t r = v == INT16_MIN ? INT16_MAX : (int16_t)-v;
        for (unsigned c = 0; c < ch; c++) {
            const int16_t s = c ? r : v;
            t->s16[i * ch + c] = s;
            t->u8[i * ch + c] = (uint8_t)((s >> 8) + 128);
        }
        t->phase += t->step;
    }
    if (t->audio)
        uam_audio_samples(t->audio, at, t->cur_rate, ch, u8 ? UAM_SAMPLE_U8 : UAM_SAMPLE_S16,
                          u8 ? (const void *)t->u8 : t->s16, n);
    t->k += n;
    t->count += n;
    uam_clock_arm(t->clock, &t->timer, t->base + frame_ticks(t, t->k));
}

static void tone_fire(void *ctx) { make_chunk(ctx); }

static uam_status tone_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    tone *t = UAM_CONTAINER_OF(d, tone, dev);
    switch (off) {
    case TEST_TONE_CTRL:   *val = t->ctrl; break;
    case TEST_TONE_RATE:   *val = t->rate; break;
    case TEST_TONE_STEP:   *val = t->step; break;
    case TEST_TONE_AMP:    *val = t->amp; break;
    case TEST_TONE_MODE:   *val = t->mode; break;
    case TEST_TONE_BLOCK:  *val = t->block; break;
    case TEST_TONE_SAMPLE: *val = t->sample; break;
    case TEST_TONE_COUNT:  *val = (uint32_t)t->count; break;
    case TEST_TONE_PHASE:  *val = t->phase; break;
    default:               *val = 0; break;
    }
    return UAM_OK;
}

static uam_status tone_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    tone *t = UAM_CONTAINER_OF(d, tone, dev);
    const uint32_t v = (uint32_t)val;
    switch (off) {
    case TEST_TONE_CTRL:
        if ((v & 1) && !(t->ctrl & 1)) {
            t->ctrl = 1;
            t->cur_rate = t->rate;
            t->base = uam_device_now(d);
            t->k = 0;
            make_chunk(t);
        } else if (!(v & 1) && (t->ctrl & 1)) {
            t->ctrl = 0;
            uam_clock_cancel(t->clock, &t->timer);
        }
        break;
    case TEST_TONE_RATE:
        if (v && v <= UAM_AUDIO_MAX_RATE)
            t->rate = v;
        break;
    case TEST_TONE_STEP:   t->step = v; break;
    case TEST_TONE_AMP:    t->amp = v > 32767 ? 32767 : v; break;
    case TEST_TONE_MODE:   t->mode = v & 0x113; break;
    case TEST_TONE_BLOCK:
        if (v && v <= TEST_TONE_MAX_BLOCK)
            t->block = v;
        break;
    case TEST_TONE_SAMPLE: t->sample = v & 0xFFFF; break;
    default: break;
    }
    return UAM_OK;
}

static void tone_seal(uam_brick *b)
{
    tone *t = UAM_CONTAINER_OF(uam_device_of(b), tone, dev);
    t->clock = uam_device_clock(&t->dev);
}

static void tone_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    tone *t = UAM_CONTAINER_OF(uam_device_of(b), tone, dev);
    if (t->clock)
        uam_clock_cancel(t->clock, &t->timer);
    t->ctrl = 0;
    t->rate = t->cur_rate = 44100;
    t->step = 42852281;   /* 440 Hz at 44100 */
    t->amp = 8192;
    t->mode = 0;
    t->block = 256;
    t->sample = 0;
    t->base = t->k = t->count = 0;
    t->phase = 0;
}

static void tone_save(uam_brick *b, uam_state_writer *w)
{
    tone *t = UAM_CONTAINER_OF(uam_device_of(b), tone, dev);
    const uint32_t r[] = { t->ctrl, t->rate, t->step, t->amp, t->mode, t->block, t->sample,
                           t->cur_rate, t->phase };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(r); i++)
        uam_state_put_u32(w, r[i]);
    uam_state_put_u64(w, t->base);
    uam_state_put_u64(w, t->k);
    uam_state_put_u64(w, t->count);
    uam_state_put_timer(w, &t->timer);
}

static void tone_restore(uam_brick *b, uam_state_reader *r)
{
    tone *t = UAM_CONTAINER_OF(uam_device_of(b), tone, dev);
    uint32_t *const f[] = { &t->ctrl, &t->rate, &t->step, &t->amp, &t->mode, &t->block,
                            &t->sample, &t->cur_rate, &t->phase };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(f); i++)
        *f[i] = uam_state_get_u32(r);
    t->base = uam_state_get_u64(r);
    t->k = uam_state_get_u64(r);
    t->count = uam_state_get_u64(r);
    uam_state_get_timer(r, &t->timer);
}

static void tone_destroy(uam_brick *b)
{
    tone *t = UAM_CONTAINER_OF(uam_device_of(b), tone, dev);
    if (t->clock)
        uam_clock_cancel(t->clock, &t->timer);
    if (t->audio && uam_backend_taker(&t->audio->backend) == b)
        uam_backend_take(&t->audio->backend, NULL);
}

static const uam_device_ops tone_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,tone", .seal = tone_seal,
               .reset = tone_reset, .save = tone_save, .restore = tone_restore,
               .destroy = tone_destroy },
    .read = tone_read, .peek = tone_read, .write = tone_write,
};

uam_device *test_tone_create(uam_machine *m, const char *name, uam_audio *audio)
{
    tone *t = uam_device_new(m, name, sizeof(tone), &tone_ops);
    if (!t)
        return NULL;
    uam_timer_init(&t->timer, tone_fire, t);
    t->audio = audio;
    if (audio)
        uam_backend_take(&audio->backend, &t->dev.brick);
    return &t->dev;
}
