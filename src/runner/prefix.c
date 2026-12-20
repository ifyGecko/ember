/*
 * prefix.c - A stream that starts every line it passes on with a prefix (prefix.h): what the
 * runner gives each machine of a world of several for its traces and logs, so that a line
 * names the machine it is about ("a: link msg0 tx ...").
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
    FILE *to;
    bool  at_start;   /* the next byte begins a line */
    char  prefix[];
} prefix_cookie;

static ssize_t prefix_write(void *c, const char *buf, size_t len)
{
    prefix_cookie *p = c;
    size_t i = 0;
    while (i < len) {
        if (p->at_start) {
            fputs(p->prefix, p->to);
            p->at_start = false;
        }
        const char *nl = memchr(buf + i, '\n', len - i);
        const size_t n = nl ? (size_t)(nl - (buf + i)) + 1 : len - i;
        fwrite(buf + i, 1, n, p->to);
        i += n;
        p->at_start = nl != NULL;
    }
    return (ssize_t)len;
}

static int prefix_close(void *c)
{
    prefix_cookie *p = c;
    int r = fflush(p->to);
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
    const size_t n = strlen(prefix) + 1;
    prefix_cookie *p = malloc(sizeof(*p) + n);
    if (!p)
        return NULL;
    p->to = to;
    p->at_start = true;
    memcpy(p->prefix, prefix, n);
#if defined(__APPLE__)
    FILE *f = funopen(p, NULL, prefix_write_bsd, NULL, prefix_close);
#else
    FILE *f = fopencookie(p, "w", (cookie_io_functions_t){ .write = prefix_write,
                                                            .close = prefix_close });
#endif
    if (!f) {
        free(p);
        return NULL;
    }
    setvbuf(f, NULL, _IONBF, 0);   /* each write passes at once: lines keep their order */
    return f;
}
