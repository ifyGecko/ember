/*
 * tone.h - A sample-generating test device (tone.c): a tone or a held sample, at a rate the
 * guest programs, a chunk of frames at a time from a timer of its own, presented to an audio
 * stream (uam/audio.h) when it has one. ember's tests only (test_audio, rv32-test -o tone=1).
 *
 * Registers (32-bit, little-endian as the bus gives them):
 *   0x00 CTRL    bit 0: run. Writing 1 while stopped starts at the access's time: the first
 *                chunk is made at once, the next ones at their times (frame k of a run at
 *                start + floor(k * clock rate / RATE) ticks). Writing 0 stops.
 *   0x04 RATE    frames a second (1 to UAM_AUDIO_MAX_RATE; another value is ignored);
 *                44100 at reset. A change while running takes effect at the next chunk,
 *                which starts the run's timing again from its time.
 *   0x08 STEP    the phase added each frame (the tone's frequency is STEP * RATE / 2^32)
 *   0x0C AMP     the amplitude, 0 to 32767 (above: 32767)
 *   0x10 MODE    bits 1:0 the wave (0 square, 1 saw, 2 SAMPLE held), bit 4 unsigned 8-bit
 *                samples (else signed 16-bit), bit 8 stereo (the right channel the left
 *                negated; else mono)
 *   0x14 BLOCK   frames a chunk, 1 to TEST_TONE_MAX_BLOCK (another value is ignored); 256
 *   0x18 SAMPLE  wave 2's value, a signed 16-bit sample
 *   0x1C COUNT   read only: the frames made since reset, low 32 bits
 *   0x20 PHASE   read only: the phase
 * Reads of other offsets are 0; writes to them are ignored. The registers, the phase, the
 * count, the run's timing and the timer are saved in snapshots: the device is the guest's,
 * and what it makes never depends on whether a stream takes it.
 */
#ifndef UAM_TEST_TONE_H
#define UAM_TEST_TONE_H

#include "uam/audio.h"
#include "uam/machine.h"

#define TEST_TONE_SIZE      0x100u
#define TEST_TONE_MAX_BLOCK 1024u

enum {
    TEST_TONE_CTRL = 0x00, TEST_TONE_RATE = 0x04, TEST_TONE_STEP = 0x08, TEST_TONE_AMP = 0x0C,
    TEST_TONE_MODE = 0x10, TEST_TONE_BLOCK = 0x14, TEST_TONE_SAMPLE = 0x18,
    TEST_TONE_COUNT = 0x1C, TEST_TONE_PHASE = 0x20,
};

/* The device, placed in m as `name` (not mapped: the caller maps it, TEST_TONE_SIZE bytes),
 * presenting to `audio` (NULL: none), which it takes (uam_backend_take). NULL, logged. */
uam_device *test_tone_create(uam_machine *m, const char *name, uam_audio *audio);

#endif /* UAM_TEST_TONE_H */
