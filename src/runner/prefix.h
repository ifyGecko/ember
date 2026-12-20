/*
 * prefix.h - A stream that starts every line written to it with `prefix` and passes it on
 * to `to` at once (unbuffered, so that lines from several such streams keep the order they
 * were written in). For the runner's world of several machines: each machine's traces and
 * logs, named by the machine ("a: "). fclose flushes `to` and frees the stream; `to` stays
 * open. NULL: out of memory.
 */
#ifndef UAM_RUNNER_PREFIX_H
#define UAM_RUNNER_PREFIX_H

#include <stdio.h>

FILE *prefix_open(FILE *to, const char *prefix);

#endif /* UAM_RUNNER_PREFIX_H */
