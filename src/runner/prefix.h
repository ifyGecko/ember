/*
 * prefix.h - A stream that starts every line written to it with `prefix` and passes each
 * line on to `to` whole, in one call, as soon as its newline is written (so that lines from
 * several such streams keep the order they were ended in, and never interleave, from one
 * thread or several). A line not ended yet waits for its newline or the close. For the
 * runner's world of several machines: each machine's traces and logs, named by the machine
 * ("a: "). fclose passes on what is left, flushes `to` and frees the stream; `to` stays
 * open. NULL: out of memory.
 */
#ifndef UAM_RUNNER_PREFIX_H
#define UAM_RUNNER_PREFIX_H

#include <stdio.h>

FILE *prefix_open(FILE *to, const char *prefix);

#endif /* UAM_RUNNER_PREFIX_H */
