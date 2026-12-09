/*
 * uam/signal.h - The Signal interface: interrupt and GPIO lines.
 *
 * A signal is an output owned by its producer (a device). It is connected to
 * at most one sink: a function plus context plus an input number. The sink
 * is called only when the level changes. Producers do not know what they are
 * connected to; the board does the wiring (wire.h: a brick publishes its signals as named
 * line ends, and a wire the board draws is carried out with uam_signal_connect).
 *
 * Connecting replays the current level into the new sink. Moving a line to
 * another sink, or to another input of the same sink, first drives the old
 * one to 0 if the line is high: an input a wire is pulled from reads as low.
 * Reconnecting to the same sink, context and input does nothing.
 * uam_signal_disconnect leaves the line with no sink; it keeps its level.
 *
 *     uam_signal_connect(&s->irq, sink, ctx, 10);   (inside a device, or a wire carried out)
 *     uam_signal_set(&s->irq, 1);
 *
 * Dependencies: none beyond common.h.
 */
#ifndef UAM_SIGNAL_H
#define UAM_SIGNAL_H

#include "uam/common.h"

typedef void (*uam_signal_sink)(void *ctx, unsigned input, int level);

typedef struct uam_signal {
    uam_signal_sink sink;
    void           *ctx;
    unsigned        input;
    int             level;
} uam_signal;

static inline void uam_signal_init(uam_signal *s)
{
    s->sink = NULL;
    s->ctx = NULL;
    s->input = 0;
    s->level = 0;
}

static inline void uam_signal_connect(uam_signal *s, uam_signal_sink sink, void *ctx, unsigned input)
{
    if (s->sink == sink && s->ctx == ctx && s->input == input)
        return;
    if (s->sink && s->level)
        s->sink(s->ctx, s->input, 0);
    s->sink = sink;
    s->ctx = ctx;
    s->input = input;
    if (sink)
        sink(ctx, input, s->level);
}

static inline void uam_signal_disconnect(uam_signal *s)
{
    uam_signal_connect(s, NULL, NULL, 0);
}

static inline void uam_signal_set(uam_signal *s, int level)
{
    level = level != 0;
    if (level == s->level)
        return;
    s->level = level;
    if (s->sink)
        s->sink(s->ctx, s->input, level);
}

#endif /* UAM_SIGNAL_H */
