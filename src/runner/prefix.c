/*
 * prefix.c - A stream that starts every line it passes on with a prefix (prefix.h): what the
 * runner gives each machine of a world of several for its traces and logs, so that a line
 * names the machine it is about ("a: link msg0 tx ..."). A line, however many calls wrote
 * it, reaches the target in one call (REDESIGN 22.9): the lines of two machines' streams
 * onto one target never interleave.
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE   /* fopencookie */
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "prefix.h"

typedef struct prefix_cookie {
    FILE  *to;
    char  *line;      /* the prefix, then the line being written: [0, len) */
    size_t len, cap;
    size_t plen;      /* the prefix's length */
} prefix_cookie;

/* The line as it stands, in one call: one stdio call takes the target's lock once, so a
 * line of another stream onto the same target (another machine's, on another thread) is
 * never written into it. */
static void put_line(prefix_cookie *p)
{
    fwrite(p->line, 1, p->len, p->to);
    p->len = p->plen;
}

static bool append(prefix_cookie *p, const char *buf, size_t n)
{
    if (p->len + n > p->cap) {
        size_t cap = p->cap * 2;
        while (cap < p->len + n)
            cap *= 2;
        char *nl = realloc(p->line, cap);
        if (!nl)
            return false;
        p->line = nl;
        p->cap = cap;
    }
    memcpy(p->line + p->len, buf, n);
    p->len += n;
    return true;
}

/* Bytes written: each line is passed on whole, prefix first, once its newline comes (a line
 * not ended yet waits for it, or for the stream's close). */
static ssize_t prefix_write(void *c, const char *buf, size_t len)
{
    prefix_cookie *p = c;
    size_t i = 0;
    while (i < len) {
        const char *nl = memchr(buf + i, '\n', len - i);
        const size_t n = nl ? (size_t)(nl - (buf + i)) + 1 : len - i;
        if (!append(p, buf + i, n)) {
            /* out of memory: what is held, then this piece, as they come */
            put_line(p);
            fwrite(buf + i, 1, n, p->to);
        } else if (nl) {
            put_line(p);
        }
        i += n;
    }
    return (ssize_t)len;
}

static int prefix_close(void *c)
{
    prefix_cookie *p = c;
    if (p->len > p->plen)   /* a last line with no newline */
        put_line(p);
    int r = fflush(p->to);
    free(p->line);
    free(p);
    return r;
}

#if defined(__APPLE__)
static int prefix_write_bsd(void *c, const char *buf, int len)
{
    return (int)prefix_write(c, buf, (size_t)len);
}
#endif

FILE *prefix_open(FILE *to, const char *prefix)
{
    const size_t n = strlen(prefix);
    prefix_cookie *p = malloc(sizeof(*p));
    if (!p)
        return NULL;
    p->to = to;
    p->plen = p->len = n;
    p->cap = n + 128;
    if (!(p->line = malloc(p->cap))) {
        free(p);
        return NULL;
    }
    memcpy(p->line, prefix, n);
#if defined(__APPLE__)
    FILE *f = funopen(p, NULL, prefix_write_bsd, NULL, prefix_close);
#else
    FILE *f = fopencookie(p, "w", (cookie_io_functions_t){ .write = prefix_write,
                                                            .close = prefix_close });
#endif
    if (!f) {
        free(p->line);
        free(p);
        return NULL;
    }
    setvbuf(f, NULL, _IONBF, 0);   /* each write reaches the cookie at once: lines keep their
                                    * order */
    return f;
}
