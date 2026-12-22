/*
 * script_text.h - What the console's expect/send script (chardev_backends.c) and the
 * scripted input file (input_script.c) share, so that one person writes both the same way:
 * the escapes of a step's text, the lines of a script (one step a line, blank lines and
 * lines starting with # skipped, the line end's \r and \n taken off), a step's keyword and
 * the text after its single space, and the matcher of an expected pattern in a stream of
 * output (a failure table: a match found at any point of the output, across writes).
 * Internal to src/host.
 */
#ifndef UAM_HOST_SCRIPT_TEXT_H
#define UAM_HOST_SCRIPT_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decode \n \r \t \\ \xHH escapes (any other \C is C) of the NUL-ended s into out (room for
 * strlen(s) bytes); the decoded length. */
size_t script_unescape(const char *s, uint8_t *out);

/* Each step line of text (len bytes; NUL bytes end nothing) in order: fn(ctx, line number,
 * the line, NUL-ended and writable, its \r\n taken off), blank lines and lines starting
 * with # skipped. Stops at the first fn that returns false: false then (and false when out
 * of memory). */
typedef bool (*script_line_fn)(void *ctx, size_t lineno, char *line);
bool script_lines(const char *text, size_t len, script_line_fn fn, void *ctx);

/* The whole file at path, read into *text (NUL-ended; freed by the caller), its length in
 * *len; false: it cannot be read (errno set). */
bool script_read_file(const char *path, char **text, size_t *len);

/* The text of a step line `line` whose keyword is kw: what follows "kw " (verbatim, possibly
 * empty), "" for the keyword alone; NULL when the line is not that keyword's. */
const char *script_word(const char *line, const char *kw);

/* An expected pattern's failure table (fail[i]: the longest proper border of pat[0..i]),
 * len entries, allocated; NULL when out of memory or len is 0. */
uint32_t *script_match_table(const uint8_t *pat, size_t len);
/* The pattern's matched length after byte c, from k matched before (k < len): len when it
 * is found. */
static inline size_t script_match_step(const uint8_t *pat, const uint32_t *fail, size_t k,
                                       uint8_t c)
{
    while (k && pat[k] != c)
        k = fail[k - 1];
    if (pat[k] == c)
        k++;
    return k;
}

#endif /* UAM_HOST_SCRIPT_TEXT_H */
