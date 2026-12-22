/*
 * script_text.c - The text of scripts: escapes, step lines, keywords and the pattern
 * matcher, shared by the console's script and the scripted input file (script_text.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "script_text.h"

size_t script_unescape(const char *s, uint8_t *out)
{
    size_t n = 0;
    while (*s) {
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
            case 'n': out[n++] = '\n'; s++; break;
            case 'r': out[n++] = '\r'; s++; break;
            case 't': out[n++] = '\t'; s++; break;
            case 'x': {
                char hex[3] = { 0 };
                if (s[1] && s[2]) {
                    hex[0] = s[1];
                    hex[1] = s[2];
                    out[n++] = (uint8_t)strtoul(hex, NULL, 16);
                    s += 3;
                } else {
                    s++;
                }
                break;
            }
            default: out[n++] = (uint8_t)*s++; break;
            }
        } else {
            out[n++] = (uint8_t)*s++;
        }
    }
    return n;
}

bool script_lines(const char *text, size_t len, script_line_fn fn, void *ctx)
{
    char *line = NULL;
    size_t cap = 0, lineno = 0;
    bool ok = true;
    for (size_t at = 0; ok && at < len;) {
        const char *nl = memchr(text + at, '\n', len - at);
        const size_t end = nl ? (size_t)(nl - text) + 1 : len;
        size_t got = end - at;
        lineno++;
        if (got + 1 > cap) {
            char *nb = realloc(line, got + 1);
            if (!nb) {
                ok = false;
                break;
            }
            line = nb;
            cap = got + 1;
        }
        memcpy(line, text + at, got);
        line[got] = 0;
        at = end;
        while (got && (line[got - 1] == '\n' || line[got - 1] == '\r'))
            line[--got] = 0;
        if (!line[0] || line[0] == '#')
            continue;
        ok = fn(ctx, lineno, line);
    }
    free(line);
    return ok;
}

bool script_read_file(const char *path, char **text, size_t *len)
{
    *text = NULL;
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap + 1);
    while (buf) {
        n += fread(buf + n, 1, cap - n, f);
        if (n < cap)
            break;
        char *nb = realloc(buf, 2 * cap + 1);
        if (!nb) {
            free(buf);
            buf = NULL;
            break;
        }
        buf = nb;
        cap *= 2;
    }
    const bool err = ferror(f);
    fclose(f);
    if (!buf || err) {
        free(buf);
        return false;
    }
    buf[n] = 0;
    *text = buf;
    *len = n;
    return true;
}

const char *script_word(const char *line, const char *kw)
{
    const size_t k = strlen(kw);
    if (strncmp(line, kw, k))
        return NULL;
    if (!line[k])
        return "";
    return line[k] == ' ' ? line + k + 1 : NULL;
}

uint32_t *script_match_table(const uint8_t *pat, size_t len)
{
    uint32_t *fail = len ? malloc(len * sizeof(*fail)) : NULL;
    if (!fail)
        return NULL;
    fail[0] = 0;
    for (size_t j = 1, k = 0; j < len; j++) {
        while (k && pat[j] != pat[k])
            k = fail[k - 1];
        if (pat[j] == pat[k])
            k++;
        fail[j] = (uint32_t)k;
    }
    return fail;
}
