/*
 * guard.c - Guarded and watched guest memory (uam/guard.h).
 *
 * A guard set is an instrument on one address space holding its guards. Each guard is one
 * bus watch per physically contiguous piece of its range: a fault watch (UAM_WATCH_FAULT)
 * for STOP and FAULT, a plain one for LOG. The watch callback records the hit in the
 * machine's record of hits (every set's, the return guard's and the heaps') and, for
 * STOP, asks the running processor's executor to stop at the exception the refused
 * access raises.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "uam/guard.h"
#include "uam/instrument.h"
#include "uam/machine_core.h"

typedef struct guard guard;
typedef struct guard_set guard_set;

typedef struct piece {
    guard   *g;
    uint64_t pa, len;   /* physical [pa, pa + len) */
    uint64_t off;       /* where it starts in the guard's range */
    int      wid;
} piece;

struct guard {
    guard_set            *set;
    int                   id;
    char                 *name;
    uam_guard_spec        spec;
    uam_bus              *bus;        /* the space's, once its pieces are watched there */
    piece                *pieces;
    uint32_t              n_pieces;
};

/* The instrument: its space and its guards, in the order added. */
struct guard_set {
    uam_instrument        base;
    uam_space            *space;
    guard               **g;
    uint32_t              n, cap;
};

/* The machine's record of hits, whatever found them (m->guards). */
struct uam_guard_record {
    uam_machine          *m;
    int                   next_id;     /* guard ids, unique in the machine */
    uint64_t              hits;
    bool                  has_last;
    uam_guard_hit         last;
    uam_subs              observers;   /* uam_machine_add_guard_observer */
    FILE                 *log;
};

static void set_err(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_err(char *err, size_t n, const char *fmt, ...)
{
    if (!err || !n)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

const char *uam_guard_action_str(uam_guard_action a)
{
    switch (a) {
    case UAM_GUARD_STOP:  return "stop";
    case UAM_GUARD_FAULT: return "fault";
    case UAM_GUARD_LOG:   return "log";
    }
    return "?";
}

static struct uam_guard_record *guard_record(uam_machine *m)
{
    if (!m->guards) {
        m->guards = calloc(1, sizeof(*m->guards));
        if (m->guards) {
            m->guards->m = m;
            m->guards->next_id = 1;
            m->guards->log = stderr;
        }
    }
    return m->guards;
}

const char *uam_guard_kind_str(uam_guard_kind k)
{
    switch (k) {
    case UAM_GUARD_ACCESS:           return "access";
    case UAM_GUARD_RETURN:           return "return";
    case UAM_GUARD_HEAP_REDZONE:     return "heap-redzone";
    case UAM_GUARD_HEAP_FREED:       return "heap-freed";
    case UAM_GUARD_HEAP_WILD:        return "heap-wild";
    case UAM_GUARD_HEAP_DOUBLE_FREE: return "heap-double-free";
    case UAM_GUARD_HEAP_BAD_FREE:    return "heap-bad-free";
    }
    return "?";
}

void uam_guard_hit_describe(const uam_guard_hit *h, char *buf, size_t n)
{
    const unsigned long long a = h->addr, s0 = h->start, len = h->len;
    char acc[48];
    int k = 0;
    if (n)
        buf[0] = '\0';
    snprintf(acc, sizeof(acc), "%s %u at 0x%llx", h->is_write ? "write" : "read", h->size, a);
    switch (h->kind) {
    case UAM_GUARD_ACCESS: {
        const int64_t rel = (int64_t)(h->addr - h->start);
        if (rel < 0)
            snprintf(buf, n, "%s: %llu before guard %s [0x%llx, 0x%llx)", acc,
                     (unsigned long long)-rel, h->name, s0, s0 + len);
        else
            snprintf(buf, n, "%s: +%llu into guard %s [0x%llx, 0x%llx)", acc,
                     (unsigned long long)rel, h->name, s0, s0 + len);
        return;
    }
    case UAM_GUARD_RETURN:
        snprintf(buf, n, "returns to 0x%llx, which no call returns to", a);
        return;
    case UAM_GUARD_HEAP_REDZONE:
        if (h->addr < h->start)
            k = snprintf(buf, n, "%s: %llu before the %llu-byte block at 0x%llx", acc,
                         s0 - a, len, s0);
        else
            k = snprintf(buf, n, "%s: %llu past the end of the %llu-byte block at 0x%llx", acc,
                         a + h->size - (s0 + len), len, s0);
        break;
    case UAM_GUARD_HEAP_FREED:
        k = snprintf(buf, n, "%s: +%llu in the freed %llu-byte block at 0x%llx", acc, a - s0, len, s0);
        break;
    case UAM_GUARD_HEAP_WILD:
        snprintf(buf, n, "%s: heap memory in no block", acc);
        return;
    case UAM_GUARD_HEAP_DOUBLE_FREE:
        k = snprintf(buf, n, "frees the %llu-byte block at 0x%llx again", len, s0);
        break;
    case UAM_GUARD_HEAP_BAD_FREE:
        if (h->len || h->start)
            k = snprintf(buf, n, "frees 0x%llx, +%llu in the %llu-byte block at 0x%llx", a, a - s0,
                         len, s0);
        else
            k = snprintf(buf, n, "frees 0x%llx, which starts no block", a);
        break;
    }
    if (k < 0 || (size_t)k >= n)
        return;
    if (h->site[0])
        k += snprintf(buf + k, n - (size_t)k, ", allocated at 0x%llx", (unsigned long long)h->site[0]);
    if (h->site[1] && (size_t)k < n)
        snprintf(buf + k, n - (size_t)k, ", freed at 0x%llx", (unsigned long long)h->site[1]);
}

/* Who made the access: its hart's name, "cpuN" for a processor of no hart. */
static const char *who(const uam_guard_hit *h, char *buf, size_t n)
{
    if (h->hart)
        return h->hart;
    snprintf(buf, n, "cpu%u", h->cpu);
    return buf;
}

/* The hits that are not an access to a guard's own range. */
static void format_other(const uam_guard_hit *h, char *buf, size_t n)
{
    char wb[24];
    int k = snprintf(buf, n, "guard %s (%s): %s pc 0x%llx ", h->name ? h->name : "?",
                     uam_guard_action_str(h->action), who(h, wb, sizeof(wb)),
                     (unsigned long long)h->pc);
    if (k >= 0 && (size_t)k < n)
        uam_guard_hit_describe(h, buf + k, n - (size_t)k);
}

void uam_guard_hit_format(const uam_guard_hit *h, char *buf, size_t n)
{
    if (h->kind != UAM_GUARD_ACCESS) {
        format_other(h, buf, n);
        return;
    }
    int64_t rel = (int64_t)(h->addr - h->start);
    char where[64];
    if (rel < 0)
        snprintf(where, sizeof(where), "%llu before its start", (unsigned long long)-rel);
    else
        snprintf(where, sizeof(where), "+%llu", (unsigned long long)rel);
    char wb[24];
    int k = snprintf(buf, n, "guard %s (%s): %s pc 0x%llx %s %u at 0x%llx (%s",
                     h->name, uam_guard_action_str(h->action), who(h, wb, sizeof(wb)),
                     (unsigned long long)h->pc,
                     h->is_write ? "write" : "read", h->size, (unsigned long long)h->addr, where);
    if (k < 0 || (size_t)k >= n)
        return;
    if (h->paddr != h->addr)
        k += snprintf(buf + k, n - (size_t)k, ", physical 0x%llx", (unsigned long long)h->paddr);
    if (k < 0 || (size_t)k >= n)
        return;
    if (h->is_write || h->action == UAM_GUARD_LOG)
        snprintf(buf + k, n - (size_t)k, ") value 0x%llx", (unsigned long long)h->val);
    else
        snprintf(buf + k, n - (size_t)k, ")");
}

static void recorded(struct uam_guard_record *s, bool in_access);

static void on_access(void *ctx, uint64_t pa, unsigned size, bool is_write, uint64_t val)
{
    const piece *p = ctx;
    const guard *g = p->g;
    uam_machine *m = g->set->base.brick.machine;
    struct uam_guard_record *s = m->guards;
    unsigned hart = uam_machine_current_cpu(m);
    const uam_cpu *cpu = uam_machine_cpu(m, hart);
    const bool refused = g->spec.action != UAM_GUARD_LOG;
    s->last = (uam_guard_hit){
        .id = g->id, .name = g->name, .action = g->spec.action, .cpu = hart,
        .hart = uam_cpu_brick(cpu) ? uam_cpu_brick(cpu)->name : NULL,
        .pc = cpu->insn_pc,   /* the accessing instruction */
        .addr = g->spec.addr + p->off + (pa - p->pa),   /* wraps when it starts earlier */
        .start = g->spec.addr, .len = g->spec.len, .paddr = pa, .size = size,
        .is_write = is_write, .val = refused && !is_write ? 0 : val,
    };
    recorded(s, true);
}

/* s->last was just set: count it, act on it, tell the observer. */
static void recorded(struct uam_guard_record *s, bool in_access)
{
    uam_machine *m = s->m;
    s->has_last = true;
    s->hits++;
    if (s->last.action == UAM_GUARD_STOP)
        uam_exec_request_fault_stop(uam_machine_exec(m, s->last.cpu),
                                    in_access ? &s->last.pc : NULL);
    if (s->last.action == UAM_GUARD_LOG && s->log) {
        /* The icount, as every trace line has it, so the line can be placed among them. */
        char line[320];
        uam_origin o;
        uam_guard_hit_format(&s->last, line, sizeof(line));
        if (uam_origin_get(&o))
            fprintf(s->log, "%s icount=%llu\n", line, (unsigned long long)o.icount);
        else
            fprintf(s->log, "%s\n", line);
    }
    if (s->observers.live) {
        uam_subs *l = &s->observers;
        for (uint32_t i = 0, n = uam_subs_begin(l); i < n; i++) {
            uam_sub e;
            if (uam_subs_at(l, i, &e))
                ((uam_guard_observer_fn)e.fn)(e.ctx, m, &s->last);
        }
        uam_subs_end(l);
    }
}

void uam_machine_guard_report(uam_machine *m, const uam_guard_hit *hit, bool in_access)
{
    struct uam_guard_record *s = guard_record(m);
    if (!s)
        return;
    s->last = *hit;
    recorded(s, in_access);
}

static void free_guard(guard *g)
{
    for (uint32_t i = 0; i < g->n_pieces; i++)
        if (g->pieces[i].wid > 0)
            uam_bus_remove_watch(g->bus, g->pieces[i].wid);
    free(g->pieces);
    free(g->name);
    free(g);
}

/* The physical pieces of g's range in space sp: one per page for a virtual range, merged
 * where consecutive pages are physically contiguous. A guard watches loads and stores, so
 * a virtual range is translated as data is, by the first hart of the space: where data
 * and code live in different spaces (AVR, PIC) the debug view is the code space. A
 * store-only guard takes the store translation, any other the load one; if that is
 * refused (privilege, protection) the debug view, which ignores both, decides. */
static bool split(uam_space *sp, guard *g, char *err, size_t errlen)
{
    const uam_guard_spec *s = &g->spec;
    uam_hart *h = uam_space_hart(sp);
    if (!s->phys && !h) {
        set_err(err, errlen, "no hart executes in space %s to translate virtual 0x%llx (p: "
                "gives a physical address)", sp->brick.name, (unsigned long long)s->addr);
        return false;
    }
    uam_cpu *cpu = h ? h->cpu : NULL;
    const bool virt = !s->phys && cpu->isa->translate;
    const uam_xlate_kind kind = s->dir == UAM_GUARD_WRITE ? UAM_XLATE_STORE : UAM_XLATE_LOAD;
    uint64_t cap = virt ? s->len / UAM_PAGE_SIZE + 2 : 1;
    g->pieces = calloc(cap, sizeof(*g->pieces));
    if (!g->pieces) {
        set_err(err, errlen, "out of memory");
        return false;
    }
    for (uint64_t off = 0; off < s->len;) {
        uint64_t va = s->addr + off, pa = va, chunk = s->len - off;
        if (virt) {
            uam_xlate xl = { 0 };
            if (cpu->isa->translate(cpu, va, kind, &xl) != UAM_OK
                && cpu->isa->translate(cpu, va, UAM_XLATE_DEBUG, &xl) != UAM_OK) {
                set_err(err, errlen, "processor %u does not map virtual 0x%llx", cpu->index,
                        (unsigned long long)va);
                return false;
            }
            if (!xl.fixed && !xl.regs_only)
                cpu->xlate_tables = true;
            pa = xl.paddr;
            const uint64_t room = uam_page_room(va, xl.page_shift);
            if (chunk > room)
                chunk = room;
        }
        if (g->n_pieces == cap) {   /* parts of pages are more pieces than pages */
            piece *p = realloc(g->pieces, 2 * cap * sizeof(*p));
            if (!p) {
                set_err(err, errlen, "out of memory");
                return false;
            }
            g->pieces = p;
            cap *= 2;
        }
        piece *last = g->n_pieces ? &g->pieces[g->n_pieces - 1] : NULL;
        if (last && last->pa + last->len == pa)
            last->len += chunk;
        else
            g->pieces[g->n_pieces++] = (piece){ .g = g, .pa = pa, .len = chunk, .off = off };
        off += chunk;
    }
    return true;
}

/* The instrument as a guard set (NULL: it is not). */
static guard_set *set_of(uam_instrument *i);

int uam_guard_add(uam_instrument *set, const uam_guard_spec *spec, char *err, size_t errlen)
{
    if (err && errlen)
        err[0] = '\0';
    guard_set *gs = set_of(set);
    if (!gs) {
        set_err(err, errlen, "not a guard set");
        return -1;
    }
    if (!spec->len || spec->addr + spec->len - 1 < spec->addr) {
        set_err(err, errlen, "a guard needs a length that stays within the address space");
        return -1;
    }
    if (!(spec->dir & UAM_GUARD_RW) || (spec->dir & ~(unsigned)UAM_GUARD_RW)) {
        set_err(err, errlen, "a guard's direction is read, write or both");
        return -1;
    }
    if (spec->action != UAM_GUARD_STOP && spec->action != UAM_GUARD_FAULT
        && spec->action != UAM_GUARD_LOG) {
        set_err(err, errlen, "unknown guard action");
        return -1;
    }
    uam_space *sp = gs->space;
    struct uam_guard_record *s = guard_record(set->brick.machine);
    if (gs->n == gs->cap) {
        uint32_t ncap = gs->cap ? 2 * gs->cap : 4;
        guard **ng = realloc(gs->g, sizeof(*ng) * ncap);
        if (ng) {
            gs->g = ng;
            gs->cap = ncap;
        }
    }
    guard *g = s && gs->n < gs->cap ? calloc(1, sizeof(*g)) : NULL;
    if (!g) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    g->set = gs;
    g->id = s->next_id++;
    g->spec = *spec;
    char dflt[24];
    snprintf(dflt, sizeof(dflt), "guard%d", g->id);
    g->name = strdup(spec->name ? spec->name : dflt);
    g->spec.name = g->name;
    if (!g->name) {
        set_err(err, errlen, "out of memory");
        free_guard(g);
        return -1;
    }
    if (!split(sp, g, err, errlen)) {
        free_guard(g);
        return -1;
    }
    g->bus = uam_space_bus(sp);
    unsigned kinds = spec->dir | (spec->action == UAM_GUARD_LOG ? 0u : (unsigned)UAM_WATCH_FAULT);
    for (uint32_t i = 0; i < g->n_pieces; i++) {
        piece *p = &g->pieces[i];
        p->wid = uam_bus_add_watch(g->bus, p->pa, p->len, kinds, on_access, p);
        if (p->wid < 0) {
            set_err(err, errlen, "out of memory");
            free_guard(g);
            return -1;
        }
    }
    gs->g[gs->n++] = g;
    return g->id;
}

bool uam_guard_remove(uam_instrument *set, int id)
{
    guard_set *gs = set_of(set);
    struct uam_guard_record *s = gs ? gs->base.brick.machine->guards : NULL;
    for (uint32_t i = 0; gs && i < gs->n; i++) {
        if (gs->g[i]->id != id)
            continue;
        if (s && s->has_last && s->last.id == id)
            s->last.name = "(removed)";   /* the name goes with the guard */
        free_guard(gs->g[i]);
        memmove(&gs->g[i], &gs->g[i + 1], sizeof(*gs->g) * (gs->n - i - 1));
        gs->n--;
        return true;
    }
    return false;
}

void uam_guard_remove_all(uam_instrument *set)
{
    guard_set *gs = set_of(set);
    while (gs && gs->n)
        uam_guard_remove(set, gs->g[gs->n - 1]->id);
}

/* Removed: its guards go. */
static void set_destroy(uam_brick *b)
{
    guard_set *gs = (guard_set *)(void *)b;
    uam_guard_remove_all(&gs->base);
    free(gs->g);
}

static const uam_instrument_ops set_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "guards", .destroy = set_destroy },
};

static guard_set *set_of(uam_instrument *i)
{
    return i && i->brick.type == &set_ops.brick ? (guard_set *)(void *)i : NULL;
}

uam_instrument *uam_guard_set_create(uam_machine *m, const char *name, uam_brick *target)
{
    uam_space *sp = target ? uam_brick_space(target) : m ? uam_machine_space(m) : NULL;
    if (!m || !sp || sp->brick.machine != m) {
        uam_log(UAM_LOG_ERROR, "guard", "%s: no machine, or a target that is not an address "
                "space of it", name ? name : "guards");
        return NULL;
    }
    if (!guard_record(m)) {
        uam_log(UAM_LOG_ERROR, "guard", "%s: out of memory", name ? name : "guards");
        return NULL;
    }
    guard_set *gs = uam_instrument_new(m, name, sizeof(*gs), &set_ops, uam_space_brick(sp));
    if (!gs)
        return NULL;
    gs->space = sp;
    return &gs->base;
}

/* Called by uam_machine_fini, after the instruments are gone. */
void uam_machine_guards_fini(uam_machine *m);
void uam_machine_guards_fini(uam_machine *m)
{
    struct uam_guard_record *s = m->guards;
    if (!s)
        return;
    uam_subs_free(&s->observers);
    free(s);
    m->guards = NULL;
}

const uam_guard_hit *uam_machine_guard_last_hit(const uam_machine *m)
{
    return m->guards && m->guards->has_last ? &m->guards->last : NULL;
}

uint64_t uam_machine_guard_hits(const uam_machine *m)
{
    return m->guards ? m->guards->hits : 0;
}

int uam_machine_add_guard_observer(uam_machine *m, uam_guard_observer_fn fn, void *ctx)
{
    struct uam_guard_record *s = fn ? guard_record(m) : NULL;
    return s ? uam_subs_add(&s->observers, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_guard_observer(uam_machine *m, int id)
{
    if (m->guards)
        uam_subs_remove(&m->guards->observers, id);
}

void uam_machine_set_guard_log(uam_machine *m, FILE *out)
{
    struct uam_guard_record *s = guard_record(m);
    if (s)
        s->log = out;
}

/* ---- text form ------------------------------------------------------------ */

static bool parse_num(const char *s, const char **end, uint64_t *out, bool suffix)
{
    char *e;
    if (*s < '0' || *s > '9')
        return false;
    uint64_t v = strtoull(s, &e, 0);
    if (suffix && (*e == 'k' || *e == 'K')) {
        v <<= 10;
        e++;
    } else if (suffix && (*e == 'm' || *e == 'M')) {
        v <<= 20;
        e++;
    }
    *out = v;
    *end = e;
    return true;
}

bool uam_guard_parse(const char *text, uam_guard_action default_action, uam_guard_spec *spec,
                     char *name, size_t namelen, char *err, size_t errlen)
{
    static const char form[] = "[p:]ADDR[-BEFORE][+AFTER][:r|w|rw][,stop|,fault|,log][,name=NAME]";
    if (err && errlen)
        err[0] = '\0';
    *spec = (uam_guard_spec){ .dir = UAM_GUARD_RW, .action = default_action };
    const char *s = text, *comma = strchr(text, ',');
    size_t range_len = comma ? (size_t)(comma - text) : strlen(text);
    if (!strncmp(s, "p:", 2)) {
        spec->phys = true;
        s += 2;
    }
    uint64_t anchor, before = 0, after = 0;
    bool sized = false;
    if (!parse_num(s, &s, &anchor, false)) {
        set_err(err, errlen, "'%s': expected %s", text, form);
        return false;
    }
    if (*s == '-') {
        if (!parse_num(s + 1, &s, &before, true) || !before) {
            set_err(err, errlen, "'%s': expected a byte count after '-'", text);
            return false;
        }
        sized = true;
    }
    if (*s == '+') {
        if (!parse_num(s + 1, &s, &after, true) || !after) {
            set_err(err, errlen, "'%s': expected a byte count after '+'", text);
            return false;
        }
        sized = true;
    }
    if (!sized)
        after = 1;
    if (*s == ':') {
        size_t n = (size_t)(text + range_len - (s + 1));
        if (n == 1 && s[1] == 'r')
            spec->dir = UAM_GUARD_READ;
        else if (n == 1 && s[1] == 'w')
            spec->dir = UAM_GUARD_WRITE;
        else if (n == 2 && !strncmp(s + 1, "rw", 2))
            spec->dir = UAM_GUARD_RW;
        else {
            set_err(err, errlen, "'%s': the direction is r, w or rw", text);
            return false;
        }
        s += 1 + n;
    }
    if (s != text + range_len) {
        set_err(err, errlen, "'%s': expected %s", text, form);
        return false;
    }
    if (before > anchor || (after && after - 1 > UINT64_MAX - anchor)) {
        set_err(err, errlen, "'%s': the range leaves the address space", text);
        return false;
    }
    spec->addr = anchor - before;
    spec->len = before + after;
    if (spec->len < before) {
        set_err(err, errlen, "'%s': the range is too long", text);
        return false;
    }
    /* The name: the range text unless name= says otherwise. */
    size_t nl = range_len < namelen ? range_len : namelen - 1;
    memcpy(name, text, nl);
    name[nl] = '\0';
    while (comma) {
        const char *o = comma + 1;
        comma = strchr(o, ',');
        size_t n = comma ? (size_t)(comma - o) : strlen(o);
        if (n == 4 && !strncmp(o, "stop", 4))
            spec->action = UAM_GUARD_STOP;
        else if (n == 5 && !strncmp(o, "fault", 5))
            spec->action = UAM_GUARD_FAULT;
        else if (n == 3 && !strncmp(o, "log", 3))
            spec->action = UAM_GUARD_LOG;
        else if (n > 5 && !strncmp(o, "name=", 5)) {
            /* the rest of the text: a name may hold commas */
            snprintf(name, namelen, "%s", o + 5);
            break;
        } else {
            set_err(err, errlen, "'%s': unknown option '%.*s' (stop, fault, log, name=NAME)",
                    text, (int)n, o);
            return false;
        }
    }
    spec->name = name;
    return true;
}

int uam_guard_add_text(uam_instrument *set, const char *text, uam_guard_action default_action,
                       char *err, size_t errlen)
{
    uam_guard_spec spec;
    char name[128];
    if (!uam_guard_parse(text, default_action, &spec, name, sizeof(name), err, errlen))
        return -1;
    return uam_guard_add(set, &spec, err, errlen);
}
