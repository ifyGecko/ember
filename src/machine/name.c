/*
 * name.c - The one resolver of the names tools take (uam/name.h), on the namespaces the
 * machine and the world keep: uam_machine_find for a machine's bricks and instruments,
 * uam_world_find for the world's own, a brick's published line and port ends.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "uam/name.h"

/* An error text built in pieces; err may be NULL. */
typedef struct msg {
    char  *s;
    size_t n, len;
} msg;

static void put(msg *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(msg *e, const char *fmt, ...)
{
    if (!e->s || !e->n || e->len >= e->n - 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(e->s + e->len, e->n - e->len, fmt, ap);
    va_end(ap);
    if (k > 0)
        e->len = e->len + (size_t)k < e->n ? e->len + (size_t)k : e->n - 1;
}

static msg msg_of(char *err, size_t errlen)
{
    if (err && errlen)
        err[0] = '\0';
    return (msg){ .s = err, .n = errlen };
}

/* " (machines: a b)" */
static void list_machines(msg *e, uam_world *w)
{
    put(e, " (machines:");
    for (unsigned i = 0; i < uam_world_nmachines(w); i++)
        put(e, " %s", uam_machine_name(uam_world_machine(w, i)));
    put(e, ")");
}

/* " (bricks: ...; instruments: ...)": what m holds, of kind `kind` alone where a selector
 * wants one (kind_only). */
static void list_bricks(msg *e, uam_machine *m, bool kind_only, uam_kind kind)
{
    put(e, " (%s:", kind_only ? kind == UAM_KIND_HART ? "harts" : "spaces" : "bricks");
    unsigned n = 0;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b))
        if (!kind_only || uam_brick_kind(b) == kind) {
            put(e, " %s", uam_brick_name(b));
            n++;
        }
    if (!n)
        put(e, " none");
    if (!kind_only && uam_machine_ninstruments(m)) {
        put(e, "; instruments:");
        for (unsigned k = 0; k < uam_machine_ninstruments(m); k++)
            put(e, " %s", uam_brick_name(&uam_machine_instrument_at(m, k)->brick));
    }
    put(e, ")");
}

static void list_world(msg *e, uam_world *w)
{
    put(e, " (the world's:");
    unsigned n = 0;
    for (uam_brick *b = uam_world_next(w, NULL); b; b = uam_world_next(w, b), n++)
        put(e, " /%s", uam_brick_name(b));
    put(e, "%s)", n ? "" : " none");
}

/* " (lines: ...; ports: ...)" of brick b. */
static void list_ends(msg *e, const uam_brick *b, unsigned want)
{
    put(e, " (");
    if (want & UAM_NAME_LINE) {
        put(e, "lines:");
        for (unsigned i = 0; i < uam_brick_nlines(b); i++)
            put(e, " %s", uam_line_name(uam_brick_line_at(b, i)));
        put(e, "%s", uam_brick_nlines(b) ? "" : " none");
    }
    if (want & UAM_NAME_PORT) {
        put(e, "%sports:", want & UAM_NAME_LINE ? "; " : "");
        for (unsigned i = 0; i < uam_brick_nports(b); i++)
            put(e, " %s", uam_port_name(uam_brick_port_at(b, i)));
        put(e, "%s", uam_brick_nports(b) ? "" : " none");
    }
    put(e, ")");
}

static uam_machine *machine_named(uam_world *w, const char *name, size_t len)
{
    for (unsigned i = 0; i < uam_world_nmachines(w); i++) {
        uam_machine *m = uam_world_machine(w, i);
        if (strlen(uam_machine_name(m)) == len && !memcmp(uam_machine_name(m), name, len))
            return m;
    }
    return NULL;
}

/* The brick part of a path (no ":END"): its machine in *mo. NULL with the reason in e. */
static uam_brick *find_brick(uam_world *w, uam_machine *in, const char *path, uam_machine **mo,
                             msg *e, bool kind_only, uam_kind kind)
{
    *mo = NULL;
    if (path[0] == '/') {                       /* a brick of the world */
        uam_brick *b = path[1] ? uam_world_find(w, path) : NULL;
        if (!b) {
            put(e, "no brick \"%s\" of the world", path);
            list_world(e, w);
        }
        return b;
    }
    const char *slash = strchr(path, '/'), *name = path;
    uam_machine *m = in;
    if (slash) {
        m = machine_named(w, path, (size_t)(slash - path));
        if (!m) {
            put(e, "no machine \"%.*s\"", (int)(slash - path), path);
            list_machines(e, w);
            return NULL;
        }
        name = slash + 1;
    } else if (!m && uam_world_nmachines(w) == 1) {
        m = uam_world_machine(w, 0);
    } else if (!m) {
        put(e, "\"%s\": the world has several machines", path);
        list_machines(e, w);
        put(e, ": write MACHINE/%s", path);
        unsigned n = 0;
        for (unsigned i = 0; i < uam_world_nmachines(w); i++)
            if (uam_machine_find(uam_world_machine(w, i), path))
                put(e, "%s%s", n++ ? " and " : " (it is in ",
                    uam_machine_name(uam_world_machine(w, i)));
        put(e, "%s", n ? ")" : " (it is in none)");
        return NULL;
    }
    uam_brick *b = *name ? uam_machine_find(m, name) : NULL;
    if (!b) {
        put(e, "no brick \"%s\" in machine %s", name, uam_machine_name(m));
        list_bricks(e, m, kind_only, kind);
        return NULL;
    }
    *mo = m;
    return b;
}

uam_status uam_name_resolve(uam_world *w, uam_machine *in, const char *path, unsigned want,
                            uam_name_ref *out, char *err, size_t errlen)
{
    msg e = msg_of(err, errlen);
    *out = (uam_name_ref){ 0 };
    if (!w && in)
        w = uam_machine_world(in);
    if (!w || !path || !*path) {
        put(&e, "an empty name");
        return UAM_ERR_INVALID;
    }
    char brick[UAM_NAME_MAX];
    const char *colon = strrchr(path, ':');
    const size_t blen = colon ? (size_t)(colon - path) : strlen(path);
    if (blen >= sizeof(brick)) {
        put(&e, "\"%s\": the name is too long", path);
        return UAM_ERR_INVALID;
    }
    if (colon && !(want & (UAM_NAME_LINE | UAM_NAME_PORT))) {
        put(&e, "\"%s\": a brick is wanted here, not an end of one (BRICK:END)", path);
        return UAM_ERR_INVALID;
    }
    if (!colon && !(want & UAM_NAME_BRICK)) {
        put(&e, "\"%s\": an end is wanted here: BRICK:END", path);
        return UAM_ERR_INVALID;
    }
    memcpy(brick, path, blen);
    brick[blen] = '\0';
    uam_brick *b = find_brick(w, in, brick, &out->machine, &e, false, UAM_KIND_MACHINE);
    if (!b)
        return UAM_ERR_INVALID;
    out->brick = b;
    if (!colon)
        return UAM_OK;
    const char *end = colon + 1;
    uam_line *line = NULL;
    uam_port *port = NULL;
    for (unsigned i = 0; (want & UAM_NAME_LINE) && !line && i < uam_brick_nlines(b); i++)
        if (!strcmp(uam_line_name(uam_brick_line_at(b, i)), end))
            line = uam_brick_line_at(b, i);
    for (unsigned i = 0; (want & UAM_NAME_PORT) && !port && i < uam_brick_nports(b); i++)
        if (!strcmp(uam_port_name(uam_brick_port_at(b, i)), end))
            port = uam_brick_port_at(b, i);
    if (line && port) {
        put(&e, "\"%s\" is both a line end and a port end of %s", path, uam_brick_name(b));
        return UAM_ERR_INVALID;
    }
    if (!line && !port) {
        const unsigned ends = want & (UAM_NAME_LINE | UAM_NAME_PORT);
        put(&e, "%s has no %s \"%s\"", uam_brick_name(b), ends == UAM_NAME_LINE ? "line"
            : ends == UAM_NAME_PORT ? "port" : "line or port", end);
        list_ends(&e, b, want);
        return UAM_ERR_INVALID;
    }
    out->line = line;
    out->port = port;
    return UAM_OK;
}

/* A brick of kind `kind` (a hart or a space) of machine m called `name`. */
static uam_brick *of_kind(uam_machine *m, const char *name, uam_kind kind, char *err,
                          size_t errlen)
{
    msg e = msg_of(err, errlen);
    const char *sel = kind == UAM_KIND_HART ? "hart" : "space";
    if (!m || !name || !*name) {
        put(&e, "%s=: no name", sel);
        return NULL;
    }
    put(&e, "%s=%s: ", sel, name);
    if (name[0] == '/') {
        put(&e, "a brick of the world is no %s", sel);
        return NULL;
    }
    uam_machine *mo;
    uam_brick *b = find_brick(uam_machine_world(m), m, name, &mo, &e, true, kind);
    if (b && mo != m) {
        put(&e, "a %s of machine %s, where one of %s is wanted", sel, uam_machine_name(mo),
            uam_machine_name(m));
        return NULL;
    }
    if (b && uam_brick_kind(b) != kind) {
        put(&e, "%s of %s is %s %s, not a %s", uam_brick_name(b), uam_machine_name(m),
            uam_brick_kind(b) == UAM_KIND_INSTRUMENT ? "an" : "a",
            uam_kind_name(uam_brick_kind(b)), sel);
        list_bricks(&e, m, true, kind);
        return NULL;
    }
    if (b && err && errlen)
        err[0] = '\0';
    return b;
}

uam_hart *uam_name_hart(uam_machine *m, const char *name, char *err, size_t errlen)
{
    return uam_brick_hart(of_kind(m, name, UAM_KIND_HART, err, errlen));
}

uam_space *uam_name_space(uam_machine *m, const char *name, char *err, size_t errlen)
{
    return uam_brick_space(of_kind(m, name, UAM_KIND_SPACE, err, errlen));
}

/* ---- selectors ------------------------------------------------------------------------ */

/* The value of item "KEY=VALUE", blanks around the '=' allowed; NULL: not that key. */
static char *value_of(char *item, const char *key)
{
    const size_t n = strlen(key);
    if (strncmp(item, key, n))
        return NULL;
    item += n;
    while (*item == ' ' || *item == '\t')
        item++;
    if (*item != '=')
        return NULL;
    item++;
    while (*item == ' ' || *item == '\t')
        item++;
    return item;
}

bool uam_name_take(char *list, unsigned allow, uam_name_sel *sel, char *err, size_t errlen)
{
    msg e = msg_of(err, errlen);
    *sel = (uam_name_sel){ 0 };
    if (!list)
        return true;
    char *out = list;   /* the items kept are copied down to here */
    bool ok = true, first = true;
    for (char *item = list, *next; item; item = next) {
        next = strchr(item, ',');
        if (next)
            *next++ = '\0';
        char *s = item;
        while (*s == ' ' || *s == '\t')
            s++;
        char *val;
        char *dst = NULL;
        const char *key = NULL;
        unsigned kind = 0;
        if ((val = value_of(s, "hart"))) {
            dst = sel->hart, key = "hart", kind = UAM_SEL_HART;
        } else if ((val = value_of(s, "space"))) {
            dst = sel->space, key = "space", kind = UAM_SEL_SPACE;
        }
        if (!dst) {                       /* an item of the option's own: kept */
            const size_t n = strlen(item);
            if (!first)
                *out++ = ',';
            memmove(out, item, n);
            out += n;
            first = false;
            continue;
        }
        size_t n = strlen(val);
        while (n && (val[n - 1] == ' ' || val[n - 1] == '\t' || val[n - 1] == '\r'
                     || val[n - 1] == '\n'))
            n--;
        if (ok && !(allow & kind)) {
            put(&e, "%s=%.*s: %s", key, (int)n, val, allow & UAM_SEL_HART ? "this takes hart=, "
                "not space=" : allow & UAM_SEL_SPACE ? "this takes space=, not hart="
                : "this takes no hart= or space=");
            ok = false;
        } else if (ok && dst[0]) {
            put(&e, "%s= given twice", key);
            ok = false;
        } else if (ok && (!n || n >= UAM_NAME_MAX)) {
            put(&e, "%s=%.*s: %s", key, (int)n, val, n ? "the name is too long" : "no name");
            ok = false;
        } else if (ok) {
            memcpy(dst, val, n);
            dst[n] = '\0';
        }
    }
    *out = '\0';
    return ok;
}

bool uam_name_select(uam_machine *m, const uam_name_sel *sel, uam_name_where *out, char *err,
                     size_t errlen)
{
    *out = (uam_name_where){ 0 };
    if (err && errlen)
        err[0] = '\0';
    if (sel && sel->hart[0] && !(out->hart = uam_name_hart(m, sel->hart, err, errlen)))
        return false;
    if (sel && sel->space[0] && !(out->space = uam_name_space(m, sel->space, err, errlen)))
        return false;
    if (out->hart && out->space && uam_hart_space(out->hart) != out->space) {
        msg e = msg_of(err, errlen);
        put(&e, "hart=%s, space=%s: %s executes in %s", sel->hart, sel->space,
            uam_brick_name(uam_hart_brick(out->hart)),
            uam_brick_name(uam_space_brick(uam_hart_space(out->hart))));
        return false;
    }
    if (!out->space)
        out->space = out->hart ? uam_hart_space(out->hart) : uam_machine_space(m);
    out->xlate = out->hart ? out->hart : uam_space_hart(out->space);
    return true;
}
