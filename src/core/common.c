/*
 * common.c - Status strings, logging, the origin provider and subscriber lists.
 */
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "uam/common.h"

uam_log_level uam_log_threshold = UAM_LOG_WARN;
bool uam_log_stamp;

/* Per host thread: two machines running on two threads each report their own. */
static _Thread_local uam_origin_fn g_origin_fn;
static _Thread_local void *g_origin_ctx;

void uam_origin_set_provider(uam_origin_fn fn, void *ctx, uam_origin_fn *prev_fn, void **prev_ctx)
{
    if (prev_fn)
        *prev_fn = g_origin_fn;
    if (prev_ctx)
        *prev_ctx = g_origin_ctx;
    g_origin_fn = fn;
    g_origin_ctx = fn ? ctx : NULL;
}

bool uam_origin_get(uam_origin *out)
{
    return g_origin_fn && g_origin_fn(g_origin_ctx, out);
}

char *uam_origin_format(char *buf, size_t len)
{
    uam_origin o;
    if (!len)
        return buf;
    buf[0] = 0;
    if (!uam_origin_get(&o))
        return buf;
    if (o.cpu && o.hart)
        snprintf(buf, len, " pc=0x%llx icount=%llu hart=%s", (unsigned long long)o.pc,
                 (unsigned long long)o.icount, o.hart);
    else if (o.cpu)
        snprintf(buf, len, " pc=0x%llx icount=%llu cpu=%u", (unsigned long long)o.pc,
                 (unsigned long long)o.icount, o.cpu);
    else
        snprintf(buf, len, " pc=0x%llx icount=%llu", (unsigned long long)o.pc,
                 (unsigned long long)o.icount);
    return buf;
}

/* ---- subscriber lists ---------------------------------------------------- */

int uam_subs_add_id(uam_subs *s, int id, uam_sub_fn fn, const void *obj, void *ctx)
{
    if (id < 0 || id == INT_MAX)
        return -1;
    for (uint32_t i = 0; i < s->n; i++)
        if (s->v[i].id == id)
            return -1;
    if (s->n == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 4;
        uam_sub *v = realloc(s->v, sizeof(*v) * cap);
        if (!v)
            return -1;
        s->v = v;
        s->cap = cap;
    }
    s->v[s->n++] = (uam_sub){ .fn = fn, .obj = obj, .ctx = ctx, .id = id };
    s->live++;
    if (id >= s->next_id)
        s->next_id = id + 1;
    return id;
}

int uam_subs_add(uam_subs *s, uam_sub_fn fn, const void *obj, void *ctx)
{
    return uam_subs_add_id(s, s->next_id, fn, obj, ctx);
}

void uam_subs_reclaim_(uam_subs *s)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < s->n; i++)
        if (s->v[i].id >= 0)
            s->v[k++] = s->v[i];
    s->n = k;
}

bool uam_subs_remove(uam_subs *s, int id)
{
    if (id < 0)
        return false;
    for (uint32_t i = 0; i < s->n; i++) {
        if (s->v[i].id != id)
            continue;
        s->v[i].id = -1;   /* never called again, even later in a round in progress */
        s->live--;
        if (!s->depth)
            uam_subs_reclaim_(s);
        return true;
    }
    return false;
}

void uam_subs_free(uam_subs *s)
{
    free(s->v);
    *s = (uam_subs){ 0 };
}

const char *uam_status_str(uam_status st)
{
    switch (st) {
    case UAM_OK:             return "ok";
    case UAM_ERR_FAULT:      return "access fault";
    case UAM_ERR_XLATE:      return "translation fault";
    case UAM_ERR_MISALIGNED: return "misaligned";
    case UAM_ERR_ILLEGAL:    return "illegal";
    case UAM_ERR_NOMEM:      return "out of memory";
    case UAM_ERR_INVALID:    return "invalid";
    case UAM_ERR_REJECTED:   return "input rejected";
    case UAM_ERR_EXISTS:     return "name taken";
    case UAM_ERR_SEALED:     return "sealed";
    }
    return "?";
}

unsigned uam_abi_version(void)
{
    return UAM_ABI_VERSION;
}

void uam_log(uam_log_level lvl, const char *module, const char *fmt, ...)
{
    static const char *const names[] = { "error", "warn", "info", "debug" };
    if (lvl > uam_log_threshold)
        return;
    va_list ap;
    va_start(ap, fmt);
    uam_origin o;
    if (uam_log_stamp && uam_origin_get(&o)) {
        if (o.cpu && o.hart)
            fprintf(stderr, "@%llu:%s ", (unsigned long long)o.icount, o.hart);
        else if (o.cpu)   /* a processor of no hart */
            fprintf(stderr, "@%llu:cpu%u ", (unsigned long long)o.icount, o.cpu);
        else
            fprintf(stderr, "@%llu ", (unsigned long long)o.icount);
    }
    fprintf(stderr, "[%s] %s: ", names[lvl], module);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
