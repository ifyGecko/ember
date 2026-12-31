/*
 * frontend_replay.c - Run saved inputs once each, without a fuzzer (uam/fuzz.h).
 *
 * For crash triage, regression tests and CI: a crash file saved by any fuzzer
 * reproduces the same verdict and detail, since the harness is deterministic.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "uam/fuzz.h"

struct uam_fuzz_replay {
    uam_fuzz *f;
    FILE     *out;
    char    **paths;
    size_t    n_paths, next;
    uint8_t  *data;
    size_t    last_len;      /* of the input last handed out */
    int       exit_status;
    int       rank;          /* of the verdict behind exit_status (verdict_rank) */
    uint8_t  *last_map;
    size_t    map_size;
    uint32_t *prev;          /* the buckets last_map has set (prev_valid), to update it */
    size_t    n_prev, cap_prev;
    bool      prev_valid;
};

static int path_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool add_path(uam_fuzz_replay *r, const char *p)
{
    char **np = realloc(r->paths, sizeof(*np) * (r->n_paths + 1));
    if (!np)
        return false;
    r->paths = np;
    if (!(r->paths[r->n_paths] = strdup(p)))
        return false;
    r->n_paths++;
    return true;
}

/* X<suffix> for one of the suffixes, with X among the (sorted) paths too. */
static bool is_sidecar(const uam_fuzz_replay *r, const char *p, const char *const *sidecars,
                       size_t n_sidecars)
{
    size_t len = strlen(p);
    for (size_t i = 0; i < n_sidecars; i++) {
        size_t sl = strlen(sidecars[i]);
        if (!sl || len <= sl || strcmp(p + len - sl, sidecars[i]))
            continue;
        char *base = strndup(p, len - sl);
        bool found = base && bsearch(&base, r->paths, r->n_paths, sizeof(*r->paths), path_cmp);
        free(base);
        if (found)
            return true;
    }
    return false;
}

/* Drops the sidecars from r->paths (sorted), keeping the order. */
static void drop_sidecars(uam_fuzz_replay *r, const char *dir, const char *const *sidecars,
                          size_t n_sidecars)
{
    bool *drop = n_sidecars && r->n_paths ? calloc(r->n_paths, sizeof(*drop)) : NULL;
    if (!drop)
        return;
    size_t n = 0;
    for (size_t i = 0; i < r->n_paths; i++)
        n += drop[i] = is_sidecar(r, r->paths[i], sidecars, n_sidecars);
    size_t k = 0;
    for (size_t i = 0; i < r->n_paths; i++) {
        if (drop[i])
            free(r->paths[i]);
        else
            r->paths[k++] = r->paths[i];
    }
    r->n_paths = k;
    free(drop);
    if (n)
        uam_log(UAM_LOG_INFO, "replay", "%s: skipped %zu sidecar file%s (notes beside an input)",
                dir, n, n == 1 ? "" : "s");
}

uam_fuzz_replay *uam_fuzz_replay_create(const char *path, uam_fuzz *f, FILE *out)
{
    return uam_fuzz_replay_create_ex(path, f, out, NULL, 0);
}

uam_fuzz_replay *uam_fuzz_replay_create_ex(const char *path, uam_fuzz *f, FILE *out,
                                           const char *const *sidecars, size_t n_sidecars)
{
    uam_fuzz_replay *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->f = f;
    r->out = out;
    struct stat sb;
    if (stat(path, &sb) != 0) {
        uam_log(UAM_LOG_ERROR, "replay", "cannot read %s: %s", path, strerror(errno));
        uam_fuzz_replay_destroy(r);
        return NULL;
    }
    if (S_ISDIR(sb.st_mode)) {
        DIR *d = opendir(path);
        if (!d) {
            uam_log(UAM_LOG_ERROR, "replay", "cannot open %s: %s", path, strerror(errno));
            uam_fuzz_replay_destroy(r);
            return NULL;
        }
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.')
                continue;
            size_t n = strlen(path) + strlen(e->d_name) + 2;
            char *full = malloc(n);
            if (!full)
                break;
            snprintf(full, n, "%s/%s", path, e->d_name);
            struct stat fs;
            bool ok = stat(full, &fs) != 0 || !S_ISREG(fs.st_mode) || add_path(r, full);
            free(full);
            if (!ok)
                break;
        }
        closedir(d);
        qsort(r->paths, r->n_paths, sizeof(*r->paths), path_cmp);
        drop_sidecars(r, path, sidecars, n_sidecars);
    } else if (!add_path(r, path)) {
        uam_fuzz_replay_destroy(r);
        return NULL;
    }
    return r;
}

void uam_fuzz_replay_destroy(uam_fuzz_replay *r)
{
    if (!r)
        return;
    for (size_t i = 0; i < r->n_paths; i++)
        free(r->paths[i]);
    free(r->paths);
    free(r->data);
    free(r->last_map);
    free(r->prev);
    free(r);
}

int uam_fuzz_replay_exit_status(const uam_fuzz_replay *r) { return r->exit_status; }
size_t uam_fuzz_replay_count(const uam_fuzz_replay *r) { return r->n_paths; }

const uint8_t *uam_fuzz_replay_last_map(const uam_fuzz_replay *r, size_t *size)
{
    *size = r->map_size;
    return r->last_map;
}

/* The exit status is the most severe verdict of any input: a crash (the first one
 * seen), else a hang, else a timeout, else an input that depended on memory nothing wrote
 * (with that check on), else a rejected input, else ok. So replaying a
 * directory fails when any input in it does, whatever else (or whatever order) the
 * directory holds. */
static int verdict_rank(uam_fuzz_verdict v)
{
    switch (v) {
    case UAM_FUZZ_CRASH_FAULT:
    case UAM_FUZZ_CRASH_ORACLE:
    case UAM_FUZZ_CRASH_GUARD:
    case UAM_FUZZ_CRASH_PEER:   return 5;
    case UAM_FUZZ_HANG:         return 4;
    case UAM_FUZZ_TIMEOUT:      return 3;
    case UAM_FUZZ_REJECTED:     return 1;
    case UAM_FUZZ_OK:           return 0;
    }
    return 0;
}

static int replay_next(void *ctx, uint8_t **data, size_t *len, uint64_t *id)
{
    uam_fuzz_replay *r = ctx;
    if (r->next >= r->n_paths)
        return 0;
    const char *p = r->paths[r->next];
    FILE *fp = fopen(p, "rb");
    if (!fp) {
        uam_log(UAM_LOG_ERROR, "replay", "cannot open %s: %s", p, strerror(errno));
        return -1;
    }
    free(r->data);
    r->data = NULL;
    size_t cap = 0, n = 0;
    for (;;) {
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 4096;
            uint8_t *nd = realloc(r->data, ncap);
            if (!nd) {
                fclose(fp);
                return -1;
            }
            r->data = nd;
            cap = ncap;
        }
        size_t got = fread(r->data + n, 1, cap - n, fp);
        n += got;
        if (got == 0)
            break;
    }
    bool err = ferror(fp);
    fclose(fp);
    if (err) {
        uam_log(UAM_LOG_ERROR, "replay", "reading %s failed", p);
        return -1;
    }
    *data = r->data;
    *len = n;
    r->last_len = n;
    *id = ++r->next;   /* 1-based: id 0 is the INIT report */
    return 1;
}

/* " (read 4 at 0x7ffc: 4 before guard mem-before [0x7ff8, 0x8000))" */
/* The other kinds: " (heap-redzone: write 1 at 0x...: 1 past the end of ...)" */
static void print_guard(FILE *out, const uam_guard_hit *h)
{
    if (h->kind != UAM_GUARD_ACCESS) {
        char what[320];
        uam_guard_hit_describe(h, what, sizeof(what));
        fprintf(out, " (%s: %s)", uam_guard_kind_str(h->kind), what);
        return;
    }
    int64_t rel = (int64_t)(h->addr - h->start);
    fprintf(out, " (%s %u at 0x%llx: ", h->is_write ? "write" : "read", h->size,
            (unsigned long long)h->addr);
    if (rel < 0)
        fprintf(out, "%llu before", (unsigned long long)-rel);
    else
        fprintf(out, "+%llu into", (unsigned long long)rel);
    fprintf(out, " guard %s [0x%llx, 0x%llx))", h->name, (unsigned long long)h->start,
            (unsigned long long)(h->start + h->len));
}

/* On a machine of several harts, what the line ends with: " hart=hart2 (spu)", the hart that
 * crashed, or for a hang or a timeout, which no one hart is to blame for, where each stands:
 * " harts=hart0@0x80001230,hart1@0x1a40". The ISA names the hart's group; where the groups are
 * others (uam_fuzz_config.group_by) a crash's line ends with the group too: " group=2". */
static void print_harts(FILE *out, const uam_fuzz *f, const uam_fuzz_result *r)
{
    uam_machine *m = uam_fuzz_machine(f);
    const unsigned n = uam_machine_nharts(m);
    if (n < 2)
        return;
    if (r->verdict == UAM_FUZZ_HANG || r->verdict == UAM_FUZZ_TIMEOUT) {
        for (unsigned i = 0; i < n; i++) {
            uam_hart *h = uam_machine_hart(m, i);
            fprintf(out, "%s%s@0x%llx", i ? "," : " harts=", uam_brick_name(uam_hart_brick(h)),
                    (unsigned long long)uam_hart_pc(h));
        }
    } else if (r->hart && r->verdict != UAM_FUZZ_OK) {
        fprintf(out, " hart=%s (%s)", uam_brick_name(uam_hart_brick(r->hart)),
                uam_hart_isa(r->hart)->name);
        if (uam_fuzz_grouping(f) != UAM_GROUP_BY_ISA)
            fprintf(out, " group=%u", r->group);
    }
}

#define UNINIT_RANK 2

/* "replay: NAME: uninit differs=path,output (filled run: ok, insns=N); read before any write:
 * pc=0x.. at 0x.. ..." */
static void print_uninit(FILE *out, const char *name, const uam_fuzz_uninit_result *u)
{
    static const struct { unsigned bit; const char *name; } kinds[] = {
        { UAM_FUZZ_UNINIT_VERDICT, "verdict" }, { UAM_FUZZ_UNINIT_DETAIL, "detail" },
        { UAM_FUZZ_UNINIT_INSNS, "insns" },     { UAM_FUZZ_UNINIT_PATH, "path" },
        { UAM_FUZZ_UNINIT_OUTPUT, "output" },
    };
    fprintf(out, "replay: %s: uninit differs=", name);
    const char *sep = "";
    for (size_t i = 0; i < UAM_ARRAY_LEN(kinds); i++)
        if (u->kinds & kinds[i].bit) {
            fprintf(out, "%s%s", sep, kinds[i].name);
            sep = ",";
        }
    fprintf(out, " (filled run: %s, insns=%llu)", uam_fuzz_verdict_str(u->verdict),
            (unsigned long long)u->insns);
    if (u->n_touch) {
        fputs("; read before any write:", out);
        for (size_t i = 0; i < u->n_touch; i++)
            fprintf(out, " pc=0x%llx at 0x%llx;", (unsigned long long)u->touch[i].pc,
                    (unsigned long long)u->touch[i].paddr);
        if (u->touch_total > u->n_touch)
            fprintf(out, " and %llu more", (unsigned long long)(u->touch_total - u->n_touch));
    } else {
        fputs("; no page nothing had written was read first (a partly written page, or a "
              "buffer's tail)", out);
    }
    fputc('\n', out);
}

static uam_status replay_report(void *ctx, uint64_t id, uam_fuzz_verdict v, uint64_t detail,
                                const uint8_t *map, size_t map_size, int kind)
{
    uam_fuzz_replay *r = ctx;
    if (!r->last_map || r->map_size != map_size) {
        free(r->last_map);
        r->map_size = 0;
        r->prev_valid = false;
        if (!(r->last_map = malloc(map_size)))
            return UAM_ERR_NOMEM;
        r->map_size = map_size;
    }
    /* The copy follows the buckets set (the harness's list), not the map size: a big
     * block-coverage map costs a replayed input no more than a small one. */
    size_t hit = 0;
    const uint32_t *hits = uam_fuzz_map_hits(r->f, map_size, &hit);
    if (hits && r->prev_valid) {
        for (size_t i = 0; i < r->n_prev; i++)
            r->last_map[r->prev[i]] = 0;
        for (size_t i = 0; i < hit; i++)
            r->last_map[hits[i]] = map[hits[i]];
    } else {
        memcpy(r->last_map, map, map_size);
    }
    r->prev_valid = false;
    if (hits && hit > r->cap_prev) {
        uint32_t *np = realloc(r->prev, sizeof(*np) * hit);
        if (np) {
            r->prev = np;
            r->cap_prev = hit;
        }
    }
    if (hits && hit <= r->cap_prev) {
        if (hit)   /* none (a run from a saved snapshot: an empty INIT map), and no list yet */
            memcpy(r->prev, hits, sizeof(*r->prev) * hit);
        r->n_prev = hit;
        r->prev_valid = true;
    } else if (!hits) {
        hit = 0;
        for (size_t i = 0; i < map_size; i++)
            hit += map[i] != 0;
    }
    if (kind != UAM_FUZZ_KIND_ITER)
        return UAM_OK;

    const uam_fuzz_result *res = uam_fuzz_last_result(r->f);
    fprintf(r->out, "replay: %s: %s", r->paths[id - 1], uam_fuzz_verdict_str(v));
    switch (v) {
    case UAM_FUZZ_CRASH_FAULT:
        fprintf(r->out, " pc=0x%llx", (unsigned long long)detail);
        if (res->exc_valid)
            fprintf(r->out, " (%s cause 0x%llx tval 0x%llx)", uam_exc_kind_str(res->exc.kind),
                    (unsigned long long)res->exc.cause, (unsigned long long)res->exc.tval);
        else
            fprintf(r->out, " (%s)", uam_stop_reason_str(res->stop));
        if (res->guard_valid)
            print_guard(r->out, &res->guard);
        break;
    case UAM_FUZZ_CRASH_GUARD:
        fprintf(r->out, " pc=0x%llx", (unsigned long long)detail);
        print_guard(r->out, &res->guard);
        break;
    case UAM_FUZZ_CRASH_ORACLE:
        if (res->reset)
            fprintf(r->out, " (reset)");
        else if (res->irq_valid)
            fprintf(r->out, " interrupt lines=0x%llx (at pc 0x%llx, handler 0x%llx)",
                    (unsigned long long)detail, (unsigned long long)res->irq.from_pc,
                    (unsigned long long)res->irq.handler_pc);
        else if (res->stop == UAM_STOP_REQUEST || res->stop == UAM_STOP_HALT)
            fprintf(r->out, " status=%lld", (long long)detail);
        else
            fprintf(r->out, " pc=0x%llx", (unsigned long long)detail);
        break;
    case UAM_FUZZ_HANG:
        fprintf(r->out, " (%s)", uam_stop_reason_str((uam_stop_reason)detail));
        break;
    case UAM_FUZZ_CRASH_PEER:
        fprintf(r->out, " machine=%s (%s", res->peer_name ? res->peer_name : "?",
                uam_stop_reason_str(res->peer_stop));
        if (res->peer_stop == UAM_STOP_REQUEST || res->peer_stop == UAM_STOP_HALT)
            fprintf(r->out, ", status=%lld", (long long)res->peer_status);
        fprintf(r->out, ") pc=0x%llx detail=0x%llx", (unsigned long long)res->peer_pc,
                (unsigned long long)detail);
        break;
    case UAM_FUZZ_REJECTED:
        fprintf(r->out, " (the route refused %zu bytes; nothing ran)", r->last_len);
        break;
    case UAM_FUZZ_OK:
    case UAM_FUZZ_TIMEOUT:
        break;
    }
    fprintf(r->out, " insns=%llu buckets=%zu", (unsigned long long)res->insns, hit);
    print_harts(r->out, r->f, res);
    fputc('\n', r->out);
    if (verdict_rank(v) > r->rank) {
        r->rank = verdict_rank(v);
        r->exit_status = uam_fuzz_exit_status(v);
    }
    if (res->uninit.diverged) {
        print_uninit(r->out, r->paths[id - 1], &res->uninit);
        if (UNINIT_RANK > r->rank) {
            r->rank = UNINIT_RANK;
            r->exit_status = UAM_FUZZ_EXIT_UNINIT;
        }
    }
    return UAM_OK;
}

const uam_fuzz_frontend uam_fuzz_replay_frontend = {
    .next_input = replay_next,
    .report     = replay_report,
};
