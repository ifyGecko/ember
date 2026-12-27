/*
 * test_audio.c - Audio streams (uam/audio.h, REDESIGN 23.9; stage B4): the class, the chunk
 * digest, the digest, WAV and pipe sinks, a sample-generating device presenting to a sink.
 *
 * The chunk digest: one chunk in either format and at any alignment has one digest, which is
 * the one audio.h defines over the samples' values (an independent reckoning here, and a
 * fixed value for a fixed chunk, so that a host of another byte order is held to it); a
 * sample, the rate, the channel count or the frame count changed changes it. The digest
 * sink: every chunk's time, digest and frame count, the running digest as audio.h defines
 * it, the counts. The WAV sink: the file read back byte for byte (header and S16
 * little-endian samples, U8 chunks widened), its header right after every chunk while the
 * stream is still open (a run killed then leaves a right file), a new rate or channel
 * count beginning PATH.1, PATH.2. The pipe sink: to a regular file (every header field and
 * every sample), to a pipe of one page that is not read (chunks dropped whole, none in part,
 * the run never blocked), to a pipe whose reader closed (the process lives, chunks dropped),
 * to a FIFO with no reader, then a reader, then none, then another (each reader starts at a
 * header). Specs and refusals. The class: never live, no input, no observer, not watched by
 * a recorder, found as "/NAME".
 *
 * A device presenting: an RV32 machine whose program programs the test tone device
 * (tests/boards/tone.c), starts it, and then, in a loop, changes its tone, wave, sample
 * format, channel count and rate, reading its frame count: the device's own timer makes a
 * chunk of 16 frames at a time at its rate. With and without a sink the machine's state
 * digest is the same; two runs present the same chunks at the same times; a snapshot taken
 * mid-run and restored runs on to the same state, and the sink, which a restore leaves as it
 * is, gets the same chunks again after it; interpreter and JIT; UAM_NEED_DETERMINISTIC takes
 * the world; a world of two such machines on the threaded runner presents what the turn
 * runner does.
 *
 * `test_audio --bench`: what a digest sink costs a second of 44.1 kHz stereo (23.11:
 * reported, not a bar).
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/audio.h"
#include "uam/isa/riscv.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "tone.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

static char tmpdir[256];

static uint64_t rng = 0x243F6A8885A308D3u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

static uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * UINT64_C(0x9E3779B97F4A7C15);
    return h ^ (h >> 29);
}

/* A test chunk of n frames of ch channels: the values (S16), the same sound as U8 (every
 * value a multiple of 256, so that U8 holds it), and the values' S16 little-endian bytes. */
typedef struct snd {
    unsigned n, ch, rate;
    int16_t *s16;
    uint8_t *u8;
    uint8_t *le;
} snd;

static snd snd_new(unsigned n, unsigned ch, unsigned rate, bool coarse)
{
    snd s = { n, ch, rate, malloc((size_t)n * ch * 2), malloc((size_t)n * ch),
              malloc((size_t)n * ch * 2) };
    for (size_t i = 0; i < (size_t)n * ch; i++) {
        const uint8_t u = (uint8_t)rnd();
        const int16_t v = coarse ? (int16_t)((u - 128) * 256) : (int16_t)rnd();
        s.s16[i] = v;
        s.u8[i] = u;
        s.le[2 * i] = (uint8_t)(uint16_t)v;
        s.le[2 * i + 1] = (uint8_t)((uint16_t)v >> 8);
    }
    return s;
}

static void snd_free(snd *s)
{
    free(s->s16);
    free(s->u8);
    free(s->le);
}

/* The chunk digest as audio.h defines it, reckoned here from the values. */
static uint64_t ref_digest(unsigned rate, unsigned ch, const int16_t *v, size_t n)
{
    const uint64_t K = UINT64_C(0x9E3779B97F4A7C15);
    uint64_t l[4] = { K, 2 * K, 3 * K, 4 * K };
    const size_t total = n * ch;
    for (size_t k = 0; 4 * k < total; k++) {
        uint64_t w = 0;
        for (unsigned j = 0; j < 4 && 4 * k + j < total; j++)
            w |= (uint64_t)(uint16_t)v[4 * k + j] << (16 * j);
        l[k % 4] = mix(l[k % 4], w);
    }
    uint64_t h = mix(mix(0, rate | (uint64_t)ch << 32), n);
    for (unsigned i = 0; i < 4; i++)
        h = mix(h, l[i]);
    return h;
}

/* ---- the chunk digest ------------------------------------------------------------------- */

static void test_digest(void)
{
    where = "chunk digest";
    static const unsigned shapes[][2] = { { 1, 1 }, { 1, 2 }, { 3, 1 }, { 2, 3 }, { 5, 2 },
                                          { 8, 2 }, { 9, 2 }, { 17, 1 }, { 100, 6 },
                                          { 441, 2 }, { 1024, 8 } };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(shapes); k++) {
        const unsigned n = shapes[k][0], ch = shapes[k][1];
        snd s = snd_new(n, ch, 44100, true);
        const uint64_t a = uam_audio_chunk_digest(44100, ch, UAM_SAMPLE_S16, s.s16, n);
        const uint64_t b = uam_audio_chunk_digest(44100, ch, UAM_SAMPLE_U8, s.u8, n);
        const uint64_t r = ref_digest(44100, ch, s.s16, n);
        CHECK(a && a == b && a == r, "%ux%u: S16 %016llx, U8 %016llx, reckoned %016llx", n, ch,
              ULL(a), ULL(b), ULL(r));
        /* S16 at an odd address. */
        uint8_t *u = malloc((size_t)n * ch * 2 + 1);
        memcpy(u + 1, s.s16, (size_t)n * ch * 2);
        CHECK(uam_audio_chunk_digest(44100, ch, UAM_SAMPLE_S16, u + 1, n) == a,
              "%ux%u: unaligned", n, ch);
        free(u);
        /* One bit of one sample, anywhere. */
        const size_t at = rnd() % ((size_t)n * ch);
        s.s16[at] ^= (int16_t)(1u << (rnd() % 16));
        CHECK(uam_audio_chunk_digest(44100, ch, UAM_SAMPLE_S16, s.s16, n) != a,
              "%ux%u: a sample changed", n, ch);
        s.s16[at] = (int16_t)((s.u8[at] - 128) * 256);
        CHECK(uam_audio_chunk_digest(22050, ch, UAM_SAMPLE_S16, s.s16, n) != a,
              "%ux%u: the rate changed", n, ch);
        if (n > 1)
            CHECK(uam_audio_chunk_digest(44100, ch, UAM_SAMPLE_S16, s.s16, n - 1) != a,
                  "%ux%u: a frame less", n, ch);
        if (ch > 1 && n > 1 && (n * ch) % 2 == 0)
            CHECK(uam_audio_chunk_digest(44100, 1, UAM_SAMPLE_S16, s.s16, (size_t)n * ch) != a,
                  "%ux%u: the same samples as mono", n, ch);
        snd_free(&s);
        /* Values U8 cannot hold: the reckoning only. */
        snd f = snd_new(n, ch, 8000, false);
        CHECK(uam_audio_chunk_digest(8000, ch, UAM_SAMPLE_S16, f.s16, n)
              == ref_digest(8000, ch, f.s16, n), "%ux%u: full-range values", n, ch);
        snd_free(&f);
    }
    /* A fixed chunk's digest: the same on every host, whatever its byte order. */
    int16_t fixed[10];
    for (int i = 0; i < 10; i++)
        fixed[i] = (int16_t)(i * 3001 - 15000);
    const uint64_t fx = uam_audio_chunk_digest(48000, 2, UAM_SAMPLE_S16, fixed, 5);
    CHECK(fx == UINT64_C(0xe9d003f9195bc9d1), "the fixed chunk: %016llx", ULL(fx));
    int16_t px = 0;
    CHECK(!uam_audio_chunk_digest(0, 1, UAM_SAMPLE_S16, &px, 1)
          && !uam_audio_chunk_digest(UAM_AUDIO_MAX_RATE + 1, 1, UAM_SAMPLE_S16, &px, 1)
          && !uam_audio_chunk_digest(8000, 0, UAM_SAMPLE_S16, &px, 1)
          && !uam_audio_chunk_digest(8000, UAM_AUDIO_MAX_CHANNELS + 1, UAM_SAMPLE_S16, &px, 1)
          && !uam_audio_chunk_digest(8000, 1, (uam_sample_format)7, &px, 1)
          && !uam_audio_chunk_digest(8000, 1, UAM_SAMPLE_S16, &px, 0)
          && !uam_audio_chunk_digest(8000, 1, UAM_SAMPLE_S16, &px, UAM_AUDIO_MAX_FRAMES + 1)
          && !uam_audio_chunk_digest(8000, 1, UAM_SAMPLE_S16, NULL, 1),
          "a chunk uam_audio_samples refuses has digest 0");
    CHECK(uam_sample_size(UAM_SAMPLE_S16) == 2 && uam_sample_size(UAM_SAMPLE_U8) == 1
          && !uam_sample_size((uam_sample_format)0), "sample sizes");
}

/* ---- the digest sink and the class -------------------------------------------------------- */

static void test_digest_sink(void)
{
    where = "digest sink";
    uam_world *w = uam_world_new();
    uam_audio *a = uam_audio_open(w, "audio", "digest");
    CHECK(a && uam_brick_audio(uam_world_find(w, "/audio")) == a, "opened, found as /audio");
    if (!a)
        return;
    CHECK(!strcmp(uam_brick_type_name(&a->backend.brick), "audio-digest"), "its type");
    CHECK(!uam_backend_live(&a->backend) && !uam_backend_is_store(&a->backend),
          "never live, not a store");
    uint8_t byte = 1;
    CHECK(uam_stream_input(&a->backend, 0, &byte, 1) == 0, "no input enters");
    CHECK(uam_stream_add_observer(&a->backend, (uam_stream_observer_fn)(void (*)(void))abort,
                                  NULL) < 0, "no observer of input");
    CHECK(!uam_brick_audio(NULL), "NULL is no audio stream");
    uint64_t chunks = 1, frames = 1, running = 1;
    CHECK(uam_audio_digest_get(a, &chunks, &frames, &running) && !chunks && !frames && !running,
          "empty");
    uint64_t chain = 0, total = 0;
    uam_audio_mark want[6];
    for (unsigned i = 0; i < 6; i++) {
        snd s = snd_new(10 + 7 * i, 1 + i % 3, 11025 * (1 + i % 4), true);
        const uint64_t t = 1000 * (i + 1) + i;
        const bool u8 = i & 1;
        CHECK(uam_audio_samples(a, t, s.rate, s.ch, u8 ? UAM_SAMPLE_U8 : UAM_SAMPLE_S16,
                                u8 ? (const void *)s.u8 : s.s16, s.n) == UAM_OK, "chunk %u", i);
        want[i] = (uam_audio_mark){ t, ref_digest(s.rate, s.ch, s.s16, s.n), s.n };
        chain = mix(mix(chain, t), want[i].digest);
        total += s.n;
        snd_free(&s);
    }
    uam_audio_mark got[8];
    CHECK(uam_audio_digest_marks(a, got, 8) == 6 && !memcmp(got, want, sizeof(want)),
          "each chunk's time, digest and frames");
    CHECK(uam_audio_digest_marks(a, NULL, 0) == 6 && uam_audio_digest_marks(a, got, 2) == 6,
          "the count, whatever is copied");
    CHECK(uam_audio_digest_get(a, &chunks, &frames, &running) && chunks == 6 && frames == total
          && running == chain, "the running digest chains time and digest (%016llx, %016llx)",
          ULL(running), ULL(chain));
    CHECK(uam_audio_chunks(a) == 6 && uam_audio_frames(a) == total && uam_audio_dropped(a) == 0,
          "counted, none dropped");
    /* Refused chunks: nothing presented. */
    int16_t px[4] = { 0 };
    CHECK(uam_audio_samples(a, 0, 0, 1, UAM_SAMPLE_S16, px, 1) == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, UAM_AUDIO_MAX_RATE + 1, 1, UAM_SAMPLE_S16, px, 1)
             == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, 8000, 0, UAM_SAMPLE_S16, px, 1) == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, 8000, 9, UAM_SAMPLE_S16, px, 1) == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, 8000, 1, (uam_sample_format)3, px, 1) == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, 8000, 1, UAM_SAMPLE_S16, px, 0) == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, 8000, 1, UAM_SAMPLE_S16, px, UAM_AUDIO_MAX_FRAMES + 1)
             == UAM_ERR_INVALID
          && uam_audio_samples(a, 0, 8000, 1, UAM_SAMPLE_S16, NULL, 1) == UAM_ERR_INVALID
          && uam_audio_samples(NULL, 0, 8000, 1, UAM_SAMPLE_S16, px, 1) == UAM_ERR_INVALID,
          "malformed chunks refused");
    CHECK(uam_audio_chunks(a) == 6 && uam_audio_digest_marks(a, NULL, 0) == 6,
          "a refused chunk is not presented");
    /* A second stream of the name is refused; specs. */
    CHECK(!uam_audio_open(w, "audio", "digest"), "a name taken");
    CHECK(!uam_audio_open(w, "a2", "speaker") && !uam_audio_open(w, "a3", "fd:x")
          && !uam_audio_open(w, "a4", "fd:") && !uam_audio_open(w, "a5", "wav:")
          && !uam_audio_open(w, "a6", "pipe:") && !uam_audio_open(w, "a7", NULL)
          && !uam_audio_open(w, "a8", "file:x"), "unknown or empty specs refused");
    char spec[300];
    snprintf(spec, sizeof(spec), "wav:%s/none/x.wav", tmpdir);
    CHECK(!uam_audio_open(w, "a9", spec), "a WAV file that cannot be created");
    int pfd[2];
    if (pipe(pfd) == 0) {
        CHECK(!uam_audio_open(w, "a10", "fd:999999"), "a descriptor not open");
        snprintf(spec, sizeof(spec), "fd:%d", pfd[0]);
        CHECK(!uam_audio_open(w, "a11", spec), "a descriptor open for reading only");
        close(pfd[0]);
        close(pfd[1]);
    }
    CHECK(!uam_audio_digest_get(NULL, NULL, NULL, NULL) && !uam_audio_wav_files(a)
          && !uam_audio_wav_files(NULL), "not a digest sink, not a WAV sink");
    CHECK(uam_audio_chunks(NULL) == 0 && uam_audio_dropped(NULL) == 0
          && uam_audio_frames(NULL) == 0, "NULL counts nothing");
    uam_backend_close(&a->backend);
    CHECK(!uam_world_find(w, "/audio"), "closed early");
    uam_world_free(w);
}

/* ---- the WAV sink ------------------------------------------------------------------------ */

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    *len = 0;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *b = malloc(n > 0 ? (size_t)n : 1);
    *len = b && n > 0 ? fread(b, 1, (size_t)n, f) : 0;
    fclose(f);
    return b;
}

static void le_put(uint8_t *p, uint32_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* The WAV file a list of chunks of one rate and channel count makes: header, then samples. */
static uint8_t *wav_expect(unsigned rate, unsigned ch, const snd *const *parts, unsigned np,
                           size_t *len)
{
    size_t data = 0;
    for (unsigned i = 0; i < np; i++)
        data += (size_t)parts[i]->n * ch * 2;
    uint8_t *b = malloc(44 + data);
    memcpy(b, "RIFF", 4);
    le_put(b + 4, (uint32_t)(36 + data), 4);
    memcpy(b + 8, "WAVEfmt ", 8);
    le_put(b + 16, 16, 4);
    le_put(b + 20, 1, 2);
    le_put(b + 22, ch, 2);
    le_put(b + 24, rate, 4);
    le_put(b + 28, rate * ch * 2, 4);
    le_put(b + 32, ch * 2, 2);
    le_put(b + 34, 16, 2);
    memcpy(b + 36, "data", 4);
    le_put(b + 40, (uint32_t)data, 4);
    size_t at = 44;
    for (unsigned i = 0; i < np; i++) {
        memcpy(b + at, parts[i]->le, (size_t)parts[i]->n * ch * 2);
        at += (size_t)parts[i]->n * ch * 2;
    }
    *len = 44 + data;
    return b;
}

static bool file_is(const char *path, const uint8_t *want, size_t wlen)
{
    size_t len;
    uint8_t *b = slurp(path, &len);
    const bool ok = b && len == wlen && !memcmp(b, want, wlen);
    free(b);
    return ok;
}

static void test_wav_sink(void)
{
    where = "WAV sink";
    char path[300], spec[310], other[320];
    snprintf(path, sizeof(path), "%s/out.wav", tmpdir);
    snprintf(spec, sizeof(spec), "wav:%s", path);
    uam_world *w = uam_world_new();
    uam_audio *a = uam_audio_open(w, "audio", spec);
    CHECK(a && !strcmp(uam_brick_type_name(&a->backend.brick), "audio-wav"), "opened");
    if (!a)
        return;
    size_t len;
    uint8_t *b = slurp(path, &len);
    CHECK(b && len == 0 && uam_audio_wav_files(a) == 0, "created empty: no chunk yet");
    free(b);
    /* Three stereo chunks at 44100, S16, U8, S16: after each, while the stream is open, the
     * file is a right WAV of what it holds. */
    snd s[3];   /* snd_new draws: one a statement */
    s[0] = snd_new(100, 2, 44100, true);
    s[1] = snd_new(3, 2, 44100, true);
    s[2] = snd_new(1000, 2, 44100, true);
    const snd *parts[3] = { &s[0], &s[1], &s[2] };
    for (unsigned i = 0; i < 3; i++) {
        const bool u8 = i == 1;
        CHECK(uam_audio_samples(a, i, 44100, 2, u8 ? UAM_SAMPLE_U8 : UAM_SAMPLE_S16,
                                u8 ? (const void *)s[i].u8 : s[i].s16, s[i].n) == UAM_OK,
              "chunk %u", i);
        uint8_t *want = wav_expect(44100, 2, parts, i + 1, &len);
        CHECK(file_is(path, want, len), "after chunk %u (stream open): %zu bytes, byte for byte",
              i, len);
        free(want);
    }
    CHECK(uam_audio_wav_files(a) == 1, "one file");
    /* Another rate: the next file, PATH.1; then another channel count: PATH.2. */
    snd m = snd_new(50, 1, 8000, false), q = snd_new(7, 3, 8000, false);
    uam_audio_samples(a, 10, 8000, 1, UAM_SAMPLE_S16, m.s16, m.n);
    uam_audio_samples(a, 11, 8000, 1, UAM_SAMPLE_S16, m.s16, m.n);
    uam_audio_samples(a, 12, 8000, 3, UAM_SAMPLE_S16, q.s16, q.n);
    CHECK(uam_audio_wav_files(a) == 3 && uam_audio_dropped(a) == 0, "three files (%u)",
          uam_audio_wav_files(a));
    uam_world_free(w);
    uint8_t *want = wav_expect(44100, 2, parts, 3, &len);
    CHECK(file_is(path, want, len), "the first file whole after the change");
    free(want);
    const snd *mm[2] = { &m, &m }, *qq[1] = { &q };
    want = wav_expect(8000, 1, mm, 2, &len);
    snprintf(other, sizeof(other), "%s.1", path);
    CHECK(file_is(other, want, len), "%s: the mono chunks at 8000", other);
    free(want);
    unlink(other);
    want = wav_expect(8000, 3, qq, 1, &len);
    snprintf(other, sizeof(other), "%s.2", path);
    CHECK(file_is(other, want, len), "%s: three channels", other);
    free(want);
    unlink(other);
    unlink(path);
    for (unsigned i = 0; i < 3; i++)
        snd_free(&s[i]);
    snd_free(&m);
    snd_free(&q);

    /* A stream that presented nothing leaves the file empty; a next file that cannot be
     * created drops the chunks from there on. */
    w = uam_world_new();
    a = uam_audio_open(w, "audio", spec);
    uam_world_free(w);
    b = slurp(path, &len);
    CHECK(b && len == 0, "nothing presented: an empty file");
    free(b);
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/d", tmpdir);
    mkdir(dir, 0700);
    snprintf(spec, sizeof(spec), "wav:%s/x.wav", dir);
    w = uam_world_new();
    a = uam_audio_open(w, "audio", spec);
    int16_t z[2] = { 1, 2 };
    CHECK(a && uam_audio_samples(a, 0, 8000, 1, UAM_SAMPLE_S16, z, 2) == UAM_OK
          && uam_audio_dropped(a) == 0, "written");
    snprintf(other, sizeof(other), "%s/x.wav.1", dir);
    mkdir(other, 0700);   /* the next file's name taken by a directory */
    uam_audio_samples(a, 1, 16000, 1, UAM_SAMPLE_S16, z, 2);
    uam_audio_samples(a, 2, 16000, 1, UAM_SAMPLE_S16, z, 2);
    CHECK(a && uam_audio_dropped(a) == 2, "a next file that cannot be created: dropped (%llu)",
          ULL(uam_audio_dropped(a)));
    uam_world_free(w);
    rmdir(other);
    snprintf(other, sizeof(other), "%s/x.wav", dir);
    unlink(other);
    rmdir(dir);
    unlink(path);
}

/* ---- the pipe sink ----------------------------------------------------------------------- */

static uint64_t le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* The raw stream `b` (len bytes) holds whole chunks, each with its header; *n gets how many,
 * idx[] their indexes, and each is checked against the sound its index names
 * (snds[index % ns]: rate, channels, frames, the samples) and its time against 10 * index + 3. */
static bool parse_stream(const uint8_t *b, size_t len, const snd *snds, unsigned ns,
                         unsigned *n, uint64_t *idx, unsigned max)
{
    size_t at = 0;
    *n = 0;
    while (at < len) {
        if (len - at < 40 || memcmp(b + at, "UAMA", 4) || le(b + at + 4, 4) != 1)
            return false;
        const uint64_t t = le(b + at + 8, 8), i = le(b + at + 16, 8);
        const snd *s = &snds[i % ns];
        const size_t bytes = (size_t)s->n * s->ch * 2;
        if (le(b + at + 24, 4) != s->rate || le(b + at + 28, 4) != s->ch
            || le(b + at + 32, 4) != s->n || le(b + at + 36, 4) != bytes || t != 10 * i + 3
            || len - at - 40 < bytes || memcmp(b + at + 40, s->le, bytes))
            return false;
        if (*n < max)
            idx[*n] = i;
        (*n)++;
        at += 40 + bytes;
    }
    return true;
}

static void present(uam_audio *a, const snd *snds, unsigned ns, uint64_t i)
{
    const snd *s = &snds[i % ns];
    const bool u8 = i & 1;
    (void)uam_audio_samples(a, 10 * i + 3, s->rate, s->ch, u8 ? UAM_SAMPLE_U8 : UAM_SAMPLE_S16,
                            u8 ? (const void *)s->u8 : s->s16, s->n);
}

static size_t drain(int fd, uint8_t *buf, size_t cap, size_t at)
{
    for (;;) {
        ssize_t n = read(fd, buf + at, cap - at);
        if (n <= 0)
            return at;
        at += (size_t)n;
    }
}

static void test_pipe_sink(void)
{
    where = "pipe sink, file";
    snd snds[3];
    snds[0] = snd_new(100, 1, 8000, true);
    snds[1] = snd_new(4000, 2, 44100, true);
    snds[2] = snd_new(7, 3, 22050, true);
    char path[320], spec[330];
    snprintf(path, sizeof(path), "%s/raw", tmpdir);
    snprintf(spec, sizeof(spec), "pipe:%s", path);
    uam_world *w = uam_world_new();
    uam_audio *a = uam_audio_open(w, "audio", spec);
    CHECK(a && !strcmp(uam_brick_type_name(&a->backend.brick), "audio-pipe"), "opened");
    for (uint64_t i = 0; a && i < 7; i++)
        present(a, snds, 3, i);
    uam_world_free(w);
    size_t len = 0;
    uint8_t *b = slurp(path, &len);
    unsigned n = 0;
    uint64_t idx[64];
    CHECK(b && parse_stream(b, len, snds, 3, &n, idx, 64) && n == 7,
          "seven chunks, every header field and sample (%u, %zu bytes)", n, len);
    for (unsigned i = 0; i < n && i < 7; i++)
        CHECK(idx[i] == i, "chunk %u's index %llu", i, ULL(idx[i]));
    /* The header, spelt out once: chunk 0, time 3, 8000 Hz, mono, 100 frames, 200 bytes. */
    CHECK(b && len >= 40 && !memcmp(b, "UAMA\1\0\0\0\3\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
                                       "\x40\x1f\0\0\1\0\0\0\x64\0\0\0\xc8\0\0\0", 40),
          "the first header's bytes");
    free(b);
    unlink(path);

    where = "pipe sink, a reader that does not read";
    int pfd[2];
    if (pipe(pfd) != 0)
        return;
#ifdef F_SETPIPE_SZ
    fcntl(pfd[1], F_SETPIPE_SZ, 4096);
#endif
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
    snprintf(spec, sizeof(spec), "fd:%d", pfd[1]);
    w = uam_world_new();
    a = uam_audio_open(w, "audio", spec);
    CHECK(a != NULL, "fd: opened");
    const size_t cap = 1u << 22;
    uint8_t *buf = malloc(cap);
    size_t got = 0;
    /* 40 chunks, a few read now and then: most cannot be written; none is in part. */
    for (uint64_t i = 0; a && i < 40; i++) {
        present(a, snds, 3, i);
        if (i % 13 == 12)
            got = drain(pfd[0], buf, cap, got);
    }
    got = drain(pfd[0], buf, cap, got);
    CHECK(a && uam_audio_chunks(a) == 40 && uam_audio_dropped(a) > 0,
          "chunks dropped (%llu of 40)", ULL(uam_audio_dropped(a)));
    n = 0;
    CHECK(parse_stream(buf, got, snds, 3, &n, idx, 64) && n > 0
          && n + uam_audio_dropped(a) <= 40, "what reached the reader is whole chunks (%u)", n);
    for (unsigned i = 1; i < n && i < 64; i++)
        CHECK(idx[i] > idx[i - 1], "indexes rise: a gap is a chunk dropped");

    where = "pipe sink, a reader gone";
    close(pfd[0]);
    const uint64_t dropped = uam_audio_dropped(a);
    present(a, snds, 3, 40);   /* EPIPE: SIGPIPE is kept from the process */
    present(a, snds, 3, 41);
    CHECK(uam_audio_dropped(a) == dropped + 2, "the chunks after it dropped");
    sigset_t pend;
    sigpending(&pend);
    CHECK(!sigismember(&pend, SIGPIPE), "no SIGPIPE left pending");
    uam_world_free(w);
    close(pfd[1]);

    where = "pipe sink, a FIFO";
    snprintf(path, sizeof(path), "%s/fifo", tmpdir);
    snprintf(spec, sizeof(spec), "pipe:%s", path);
    CHECK(mkfifo(path, 0600) == 0, "mkfifo");
    w = uam_world_new();
    a = uam_audio_open(w, "audio", spec);
    CHECK(a != NULL, "opened with no reader, not blocking");
    present(a, snds, 3, 0);
    present(a, snds, 3, 1);
    CHECK(a && uam_audio_dropped(a) == 2, "no reader: dropped");
    int rd = open(path, O_RDONLY | O_NONBLOCK);
    present(a, snds, 3, 2);
    present(a, snds, 3, 3);
    got = drain(rd, buf, cap, 0);
    n = 0;
    CHECK(parse_stream(buf, got, snds, 3, &n, idx, 64) && n == 2 && idx[0] == 2 && idx[1] == 3,
          "a reader: the chunks from then on (%u)", n);
    close(rd);
    present(a, snds, 3, 4);   /* the reader closed: opened again later */
    present(a, snds, 3, 5);
    rd = open(path, O_RDONLY | O_NONBLOCK);
    present(a, snds, 3, 6);
    got = drain(rd, buf, cap, 0);
    n = 0;
    CHECK(parse_stream(buf, got, snds, 3, &n, idx, 64) && n == 1 && idx[0] == 6,
          "the next reader starts at a header (%u chunks)", n);
    CHECK(uam_audio_chunks(a) == 7 && uam_audio_dropped(a) == 4, "counted (%llu dropped)",
          ULL(uam_audio_dropped(a)));
    uam_world_free(w);
    close(rd);
    unlink(path);
    free(buf);
    for (unsigned i = 0; i < 3; i++)
        snd_free(&snds[i]);
}

/* ---- a device presenting ------------------------------------------------------------------ */

#define TONE_BASE 0x10000u

/* t0 = TONE_BASE; RATE = 22050; BLOCK = 16; CTRL = 1; then for ever: t2++, and every 1024:
 * STEP = (COUNT << 16) + t2, MODE = (t2 >> 10) & 0x113, SAMPLE = t2,
 * RATE = 16000 + 16000 * ((t2 >> 13) & 3). */
static const uint32_t tone_code[] = {
    0x000102B7u, 0x00005337u, 0x62230313u, 0x0062A223u, 0x01000313u, 0x0062AA23u, 0x00100313u,
    0x0062A023u, 0x00000393u, 0x00138393u, 0x3FF3FE13u, 0xFE0E1CE3u, 0x01C2AE83u, 0x010E9F13u,
    0x007F0F33u, 0x01E2A423u, 0x00A3DF93u, 0x113FFF93u, 0x01F2A823u, 0x0072AC23u, 0x00D3D593u,
    0x0035F593u, 0x00004637u, 0xE8060613u, 0x02C586B3u, 0x00C686B3u, 0x00D2A223u, 0xFB9FF06Fu,
};

/* Machine `name` of w: RAM with the program, the tone device, presenting to a (NULL: none). */
static uam_machine *tone_machine(uam_world *w, const char *name, uam_audio *a, bool jit)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        return NULL;
    uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 16);
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host, tone_code, sizeof(tone_code));
    uam_device *d = test_tone_create(m, "tone", a);
    if (!d)
        return NULL;
    uam_space_map_device(uam_machine_space(m), d, TONE_BASE, TEST_TONE_SIZE, NULL);
    uam_machine_set_reset_pc(m, 0);
    if (jit)
        uam_machine_set_jit(m, true);
    return m;
}

static uint64_t digest_of_machine(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

/* The marks of a digest sink, allocated. */
static uam_audio_mark *marks_of(const uam_audio *a, size_t *n)
{
    *n = uam_audio_digest_marks(a, NULL, 0);
    uam_audio_mark *m = calloc(*n + 1, sizeof(*m));
    uam_audio_digest_marks(a, m, *n);
    return m;
}

static void test_presenting(bool jit)
{
    where = jit ? "a device presenting, JIT" : "a device presenting, interpreter";
    enum { RUN = 8000000 };
    /* Without a sink. */
    uam_world *w0 = uam_world_new();
    uam_machine *m0 = tone_machine(w0, "main", NULL, jit);
    CHECK(m0 && uam_world_seal(w0) == UAM_OK, "sealed without a sink");
    if (!m0)
        return;
    uam_machine_run(m0, RUN);
    const uint64_t plain = digest_of_machine(m0);
    uam_world_free(w0);

    /* With a digest sink, twice; with a WAV sink and a pipe sink to a file once. */
    uam_audio_mark *marks[2] = { NULL, NULL };
    size_t nm[2] = { 0, 0 };
    uint64_t run_d[2] = { 0, 0 };
    for (unsigned k = 0; k < 2; k++) {
        uam_world *w = uam_world_new();
        uam_audio *a = uam_audio_digest_create(w, "audio");
        uam_machine *m = tone_machine(w, "main", a, jit);
        CHECK(m && uam_world_seal(w) == UAM_OK, "sealed with a sink");
        if (!m)
            return;
        CHECK(uam_backend_taker(&a->backend) == uam_machine_find(m, "tone"), "the device took it");
        CHECK(uam_world_require(w, UAM_NEED_DETERMINISTIC, "test") == UAM_OK,
              "UAM_NEED_DETERMINISTIC takes an audio stream");
        uam_machine_run(m, RUN);
        CHECK(digest_of_machine(m) == plain, "the state digest is the one without a sink");
        marks[k] = marks_of(a, &nm[k]);
        uam_audio_digest_get(a, NULL, NULL, &run_d[k]);
        uam_world_free(w);
    }
    CHECK(nm[0] > 50 && nm[0] == nm[1] && !memcmp(marks[0], marks[1], nm[0] * sizeof(**marks))
          && run_d[0] == run_d[1], "two runs, the same chunks at the same times (%zu)", nm[0]);
    for (size_t i = 1; i < nm[0]; i++)
        if (marks[0][i].time <= marks[0][i - 1].time) {
            CHECK(false, "chunk %zu's time does not rise", i);
            break;
        }
    for (const char *kind = "wav"; kind; kind = !strcmp(kind, "wav") ? "pipe" : NULL) {
        char spec[320];
        snprintf(spec, sizeof(spec), "%s:%s/dev.%s", kind, tmpdir, kind);
        uam_world *w = uam_world_new();
        uam_audio *a = uam_audio_open(w, "audio", spec);
        uam_machine *m = tone_machine(w, "main", a, jit);
        CHECK(a && m && uam_world_seal(w) == UAM_OK, "sealed with a %s sink", kind);
        if (!m)
            return;
        uam_machine_run(m, RUN);
        CHECK(digest_of_machine(m) == plain && uam_audio_chunks(a) == nm[0]
              && uam_audio_dropped(a) == 0, "a %s sink: the same state, every chunk written",
              kind);
        const unsigned files = uam_audio_wav_files(a);
        uam_world_free(w);
        snprintf(spec, sizeof(spec), "%s/dev.%s", tmpdir, kind);
        unlink(spec);
        for (unsigned f = 1; f < files; f++) {
            char p[340];
            snprintf(p, sizeof(p), "%s.%u", spec, f);
            unlink(p);
        }
    }

    /* A recorder neither watches nor names it. */
    {
        uam_world *w = uam_world_new();
        uam_audio *a = uam_audio_digest_create(w, "audio");
        uam_machine *m = tone_machine(w, "main", a, jit);
        uam_recorder *rec = uam_world_add_recorder(w, "rec", "/dev/null");
        CHECK(m && rec && uam_world_seal(w) == UAM_OK, "sealed with a recorder");
        CHECK(rec && uam_recorder_watch_all(rec) == 0
              && uam_recorder_watch(rec, &a->backend) != UAM_OK, "a recorder does not watch it");
        uam_world_free(w);
    }

    /* A snapshot mid-run, restored: the machine runs on to the same state, and the sink's
     * chain is state (backend.h, Media chains): back to the snapshot's, then on to the
     * uncut run's; in another world too, the WAV sink keeping what it wrote. */
    uam_world *w = uam_world_new();
    uam_audio *a = uam_audio_digest_create(w, "audio");
    uam_machine *m = tone_machine(w, "main", a, jit);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    if (!m)
        return;
    uam_machine_run(m, RUN / 2);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "snapshot mid-run");
    const size_t at = uam_audio_digest_marks(a, NULL, 0);
    uint64_t at_c = 0, at_f = 0, at_d = 0;
    uam_audio_digest_get(a, &at_c, &at_f, &at_d);
    uam_machine_run(m, RUN - RUN / 2);
    const size_t n1 = uam_audio_digest_marks(a, NULL, 0);
    CHECK(at > 0 && digest_of_machine(m) == plain && n1 == nm[0], "split by a snapshot: as one run");
    CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "restored");
    uint64_t c = 0, f = 0, d = 0;
    uam_audio_digest_get(a, &c, &f, &d);
    CHECK(c == at_c && f == at_f && d == at_d && uam_audio_digest_marks(a, NULL, 0) == at,
          "a restore puts the digest sink at the snapshot's chain");
    uam_machine_run(m, RUN - RUN / 2);
    CHECK(digest_of_machine(m) == plain, "run on from the snapshot: the same state");
    size_t n2;
    uam_audio_mark *all = marks_of(a, &n2);
    uam_audio_digest_get(a, &c, &f, &d);
    CHECK(n2 == n1 && !memcmp(all, marks[0], n1 * sizeof(*all)) && d == run_d[0],
          "run on from the restore: the uncut run's chunks and digest (%zu, %zu)", n1, n2);
    free(all);
    for (int digest = 1; digest >= 0; digest--) {
        char spec[320];
        snprintf(spec, sizeof(spec), "wav:%s/cut.wav", tmpdir);
        uam_world *w2 = uam_world_new();
        uam_audio *a2 = uam_audio_open(w2, "audio", digest ? "digest" : spec);
        uam_machine *m2 = tone_machine(w2, "main", a2, jit);
        CHECK(m2 && uam_world_seal(w2) == UAM_OK && uam_snapshot_restore(m2, s) == UAM_OK,
              "restored in another world (a %s sink)", digest ? "digest" : "WAV");
        if (!m2)
            break;
        uam_machine_run(m2, RUN - RUN / 2);
        CHECK(digest_of_machine(m2) == plain, "another world: the uncut run's state");
        if (digest) {
            uam_audio_digest_get(a2, &c, &f, &d);
            CHECK(c == nm[0] && d == run_d[0] && uam_audio_digest_marks(a2, NULL, 0) == nm[0] - at,
                  "another world ends with the uncut run's chain, the marks after the cut");
        } else {
            CHECK(uam_audio_chunks(a2) == nm[0] - at, "a WAV sink writes the chunks after the cut");
        }
        uam_world_free(w2);
        snprintf(spec, sizeof(spec), "%s/cut.wav", tmpdir);
        unlink(spec);
    }
    uam_snapshot_free(s);
    uam_world_free(w);
    free(marks[0]);
    free(marks[1]);
}

/* Two machines presenting, each to its sink, on the turn runner and on the threaded runner:
 * the same chunks. */
static void test_world(void)
{
    where = "a world of two, turn and threaded runners";
    uint64_t running[2][2] = { { 0 } };
    size_t chunks[2][2] = { { 0 } };
    uint64_t state[2][2] = { { 0 } };
    for (unsigned thr = 0; thr < 2; thr++) {
        uam_world *w = uam_world_new();
        uam_audio *a[2] = { uam_audio_digest_create(w, "audio0"),
                            uam_audio_digest_create(w, "audio1") };
        uam_machine *m[2] = { tone_machine(w, "a", a[0], false), tone_machine(w, "b", a[1], true) };
        if (thr) {
            const uam_threaded_runner_config cfg = { .threads = 2 };
            CHECK(uam_world_add_threaded_runner(w, "threads", &cfg) != NULL, "threaded runner");
        }
        CHECK(m[0] && m[1] && uam_world_seal(w) == UAM_OK, "sealed (%s runner)",
              thr ? "threaded" : "turn");
        if (!m[0] || !m[1])
            return;
        uam_world_run(w, UINT64_C(50000000000));   /* 50 ms */
        for (unsigned k = 0; k < 2; k++) {
            uam_audio_digest_get(a[k], NULL, NULL, &running[thr][k]);
            chunks[thr][k] = uam_audio_digest_marks(a[k], NULL, 0);
            state[thr][k] = digest_of_machine(m[k]);
        }
        uam_world_free(w);
    }
    for (unsigned k = 0; k < 2; k++)
        CHECK(chunks[0][k] > 50 && chunks[0][k] == chunks[1][k]
              && running[0][k] == running[1][k] && state[0][k] == state[1][k],
              "machine %u: %zu chunks, %016llx on the turn runner; %zu, %016llx on threads", k,
              chunks[0][k], ULL(running[0][k]), chunks[1][k], ULL(running[1][k]));
}

/* What a digest sink costs a second of 44.1 kHz stereo (23.11: reported, not a bar), in
 * chunks of 441 frames (10 ms) and of 4410 (100 ms): `test_audio --bench`. */
static void bench(void)
{
    static const unsigned chunk[] = { 441, 4410 };
    for (unsigned k = 0; k < 2; k++) {
        snd s = snd_new(chunk[k], 2, 44100, false);
        uam_world *w = uam_world_new();
        uam_audio *a = uam_audio_digest_create(w, "audio");
        double best = 1e30;
        const unsigned per_s = 44100 / chunk[k];
        enum { SECONDS = 20 };
        for (int round = 0; round < 7; round++) {
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (unsigned i = 0; i < SECONDS * per_s; i++)
                uam_audio_samples(a, i, 44100, 2, UAM_SAMPLE_S16, s.s16, s.n);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            const double us = ((double)(t1.tv_sec - t0.tv_sec) * 1e9
                               + (double)(t1.tv_nsec - t0.tv_nsec)) / 1e3 / SECONDS;
            best = us < best ? us : best;
        }
        printf("digest sink, 44.1 kHz stereo S16 in chunks of %u frames: %.1f us a second of "
               "audio (best of 7 rounds of %d s)\n", chunk[k], best, SECONDS);
        uam_world_free(w);
        snd_free(&s);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--bench")) {
        bench();
        return 0;
    }
    const char *t = getenv("TMPDIR");
    snprintf(tmpdir, sizeof(tmpdir), "%s/test_audio.XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    test_digest();
    test_digest_sink();
    test_wav_sink();
    test_pipe_sink();
    test_presenting(false);
    test_presenting(true);
    test_world();
    rmdir(tmpdir);
    printf("test_audio: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
