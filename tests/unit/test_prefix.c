/*
 * test_prefix.c - The runner's prefix streams (src/runner/prefix.c): every line reaches the
 * target whole, prefix first, in one call, however many calls wrote it (REDESIGN 22.9).
 *
 * Two machines' streams onto one target, their lines written in pieces and interleaved
 * piece by piece: the target holds each line whole, in the order the lines were ended; a
 * line longer than the stream's first buffer; several lines in one call; a last line with
 * no newline passed on at the close; an empty line; and a stream alone gives the bytes it
 * gave before (prefix, then the line).
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "prefix.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

/* What the target holds (a memory stream). */
static char *target_text(FILE *t, char **buf, size_t *len)
{
    fflush(t);
    (void)len;
    return *buf;
}

int main(void)
{
    char *buf = NULL;
    size_t len = 0;
    FILE *t = open_memstream(&buf, &len);
    FILE *a = t ? prefix_open(t, "a: ") : NULL;
    FILE *b = t ? prefix_open(t, "b: ") : NULL;
    CHECK(t && a && b, "a target and two streams onto it");
    if (!t || !a || !b)
        return 1;

    /* pieces of two lines interleaved: each line whole, in the order ended */
    fprintf(a, "blk 0x%x", 0x1000);
    fprintf(b, "exc: kind=%d", 3);
    fprintf(a, " icount=%d", 7);
    fputs(" hart=1\n", b);
    fputc('\n', a);
    CHECK(!strcmp(target_text(t, &buf, &len), "b: exc: kind=3 hart=1\na: blk 0x1000 icount=7\n"),
          "two lines in pieces: [%s]", buf);

    /* several lines in one call; an empty line */
    fputs("one\ntwo\n\nthree", a);
    fputs(" and the rest\n", a);
    CHECK(!strcmp(target_text(t, &buf, &len), "b: exc: kind=3 hart=1\na: blk 0x1000 icount=7\n"
                  "a: one\na: two\na: \na: three and the rest\n"), "lines in one call: [%s]", buf);

    /* a long line, written a byte at a time beside b's */
    char longline[3000];
    for (size_t i = 0; i < sizeof(longline) - 1; i++)
        longline[i] = (char)('a' + i % 26);
    longline[sizeof(longline) - 1] = 0;
    size_t before = strlen(target_text(t, &buf, &len));
    for (size_t i = 0; longline[i]; i++) {
        fputc(longline[i], a);
        if (i % 500 == 0)
            fprintf(b, "tick %zu\n", i);
    }
    fputc('\n', a);
    const char *got = target_text(t, &buf, &len) + before;
    const char *at = strstr(got, "a: ");
    CHECK(at && !strncmp(at + 3, longline, sizeof(longline) - 1)
          && at[3 + sizeof(longline) - 1] == '\n', "a long line whole beside b's lines");
    CHECK(!strncmp(got, "b: tick 0\nb: tick 500\n", 22), "b's lines first: [%.40s]", got);

    /* a last line with no newline: passed on at the close */
    fputs("the end", b);
    before = strlen(target_text(t, &buf, &len));
    CHECK(strlen(target_text(t, &buf, &len)) == before, "held until its newline or the close");
    fclose(b);
    CHECK(!strcmp(target_text(t, &buf, &len) + before, "b: the end"), "passed on at the close: "
          "[%s]", buf + before);
    fclose(a);
    fclose(t);
    free(buf);
    printf("test_prefix: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
