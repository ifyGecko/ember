/*
 * harness.c - Persistent-mode fuzz harness (uam/fuzz.h).
 *
 * Built only on public interfaces: PC hooks for the iteration boundaries and crash
 * pcs, the exception observer, the machine's reset hook, edge coverage, snapshots,
 * named machine inputs, input streams (the events: route) and guards (redzones around the
 * mem: route's buffer). No device, ISA or fuzzer format is named here.
 */
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/coverage.h"
#include "uam/fuzz.h"
#include "uam/guard.h"
#include "uam/input.h"
#include "uam/name.h"
#include "uam/snapshot.h"
#include "uam/world.h"

typedef enum { PH_IDLE, PH_BOOT, PH_ITER } phase;

/* The digest of the writes devices receive (uam_space_set_digest), in every space of the
 * machine (a hart's register spaces included): turned on or off, and read as one number,
 * the first space's alone when the machine has one. */
static void set_digest(uam_machine *m, bool on)
{
    for (unsigned i = 0; i < uam_machine_nspaces(m); i++)
        uam_space_set_digest(uam_machine_space_at(m, i), on);
}

static uint64_t digest(uam_machine *m)
{
    uint64_t d = uam_space_digest(uam_machine_space(m));
    for (unsigned i = 1; i < uam_machine_nspaces(m); i++)
        d = (d ^ uam_space_digest(uam_machine_space_at(m, i))) * UINT64_C(0x100000001b3);
    return d;
}

typedef struct route {
    char               *name;
    uam_fuzz_deliver_fn fn;
    void               *ctx;
} route;

/* A length field inside the input: the input's legitimate extent (mem_route.extent). */
enum { ORDER_CPU, ORDER_LE, ORDER_BE };

typedef struct mem_route {
    uint64_t addr, len_addr, max;
    bool     has_len, reject;   /* reject: refuse inputs over max instead of truncating */
    /* Redzones: STOP guards (uam/guard.h) around the buffer [addr, addr + max), virtual
     * addresses translated when they are armed.
     *   before: [addr - before_n, addr), armed at the first delivery and kept.
     *   after:  [addr + L, addr + max + after_n), re-armed for each input: everything past
     *           the input's legitimate extent L - the unused rest of the buffer, plus
     *           after_n bytes beyond it. L is the delivered byte count, or with `extent`
     *           a length field inside the input plus ext_delta (never less than the end
     *           of the field itself, which the firmware may read).
     * A direction of 0 leaves that zone out. */
    unsigned before_dir, after_dir;
    uint64_t before_n, after_n;
    bool     extent;
    uint64_t ext_off;
    unsigned ext_sz, ext_order;
    int64_t  ext_delta;
    int      before_id, after_id;
    uint64_t after_lo, after_hi;   /* the armed after zone (after_id > 0) */
    uam_instrument *zones;         /* the guard set "fuzz-redzones" (NULL: none placed) */
    /* guardabs=ADDR:N (the older form of a fixed zone; --guard does it generally) */
    bool     abs;
    uint64_t abs_addr, abs_n;
    int      abs_id;
    /* Where it writes (uam_fuzz_select_route): the space, and the hart whose view
     * translates (NULL: physical addresses). */
    uam_hart  *hart;
    uam_space *space;
    bool       big;   /* the words' byte order: the hart's, else the fuzz target's */
} mem_route;

/*
 * The events: route: an input's records, 8 bytes each (uam_fuzz_events), enter an input
 * stream, record k at k * every ticks after the begin. Record 0 enters as the input is
 * delivered, and one timer enters the others: an ordinary one of the machine's, whose place
 * among the timers of a tick is the guest's run's. It is taken off as the iteration ends
 * (run_iter), so the state an iteration leaves is one a snapshot can hold; and a restore takes
 * it back, as every timer.
 */
typedef struct events_route {
    uam_input *in;
    uint64_t   every;      /* 0: all of them at the begin */
    uam_timer  t;          /* armed for the record at `at`; initialised while in is set */
    const uint8_t *data;   /* the input, the caller's for as long as the iteration runs */
    size_t     len, at;
} events_route;

struct uam_fuzz {
    uam_machine   *m;              /* the machine under test */
    uam_fuzz_config cfg;
    uint64_t      *crash_pcs;
    uint64_t      *end_pcs;        /* distinct, copied from cfg */
    size_t         n_end_pcs;
    uint64_t      *begin_pcs;      /* cfg.begin_pc, then the distinct more_begin_pcs */
    size_t         n_begin_pcs;
    uint8_t       *map;
    uint32_t      *hits;           /* uam_fuzz_map_hits: the set buckets of the published map */
    uam_cov_touched touched;       /* buckets the coverage op set first since the last clear */
    size_t         n_hits, cap_hits;
    bool           hits_valid;     /* hits lists every set bucket: the next clear uses it */
    uam_cov_state  cov;
    uam_instrument *cov_inst;      /* the coverage instrument ("fuzz-cov"): the pass */
    uam_cov_site  *marker;         /* sites at the begin and end pcs, counted by the hooks */
    size_t         n_marker;
    uint64_t      *snap_last_pc;   /* each processor's cov last_pc when the snapshot was taken */
    unsigned       ncpus;
    uam_cpu       *hit_cpu;        /* the processor that ended the run (name_ender) */
    uam_hart      *ender;          /* its hart; NULL: no one hart ended it */
    unsigned      *group;          /* each hart's group, by index (number_groups) */
    unsigned       n_groups;
    const char    *scheme;
    char           scheme_buf[32];
    bool           has_cov;

    route         *routes;
    size_t         n_routes;
    uam_fuzz_deliver_fn deliver;
    void          *deliver_ctx;
    uam_input_fixup_fn fixup;
    void          *fixup_ctx;
    mem_route      mem;
    events_route   ev;

    uam_snapshot  *snap;
    bool           booted;
    phase          ph;
    volatile sig_atomic_t aborted;

    /* what ended the current run */
    bool           at_begin, ended, oracle, reset, exc_crash, irq_crash;
    uam_interrupt  irq;
    unsigned       depth;          /* nested levels open (paired + nested) */
    uint32_t       boot_arrivals;  /* at the begin pc during boot (cfg.begin_skip) */
    uint64_t       oracle_pc;
    uam_exception  exc;
    uint64_t       guard_hits0;    /* uam_machine_guard_hits when the iteration began */

    int            reset_hook_id;   /* its reset hook's (-1: none) */
    int            exc_hook_id;    /* the observers it added (uam_machine_add_*), or -1 */
    int            irq_hook_id;

    uam_fuzz_boot_fn     boot_fn;
    void                *boot_ctx;
    uam_fuzz_observer_fn obs_fn;
    void                *obs_ctx;

    /* compare instrumentation (uam_fuzz_set_cmp) */
    unsigned        cmp_modes;     /* UAM_FUZZ_CMP_* */
    uam_cmp_state  *cmp;
    uam_instrument *cmp_inst;      /* "fuzz-cmp" on every hart, while cmp_modes */
    bool            cmp_armed;     /* log the next iteration's compares */
    bool            cmp_valid;     /* the log is the last iteration's */

    /* uninitialised reads (uam/uninit.h): the machine has it on */
    uam_instrument *uninit;          /* the machine's uninit check (NULL: none) */
    unsigned        uninit_policy;
    uint8_t        *seen;          /* bitmap of the buckets any iteration hit (the NEW policy) */
    uint8_t        *map_save;      /* the first run's map, while the filled run uses it */
    uint32_t       *touched_save;
    uam_uninit_touch touch_keep[UAM_UNINIT_TOUCHES];   /* the filled run's, for the result */
    uint64_t       *uninit_seen;   /* details reported (open addressing, 0 = empty) */
    size_t          uninit_cap, uninit_n;

    uam_fuzz_result last;
    uam_fuzz_stats  stats;

    /* A world of several machines (REDESIGN 21.8; NULL: m is its world's one machine, and
     * the harness is what it always was): m's index, the world's snapshot at begin, and the
     * iteration's bound in world time from it. */
    uam_world     *w;
    unsigned       ti;
    uam_world_snapshot *wsnap;
    uint64_t       iter_time, begin_time;
    bool           full_restore;   /* the next restore is of every machine: something reached
                                    * one from outside a run (a refused input's route) */
    int            peer;           /* the machine whose stop ended the run (-1: none) */
};

static void clear_map(uam_fuzz *f);

#define TOUCHED_CAP 65536u   /* buckets recorded per iteration before the map is read */

static void mem_disarm(mem_route *r, uam_machine *m);
static void events_close(uam_fuzz *f);
static void events_drop(uam_fuzz *f);

void uam_fuzz_set_boot_hook(uam_fuzz *f, uam_fuzz_boot_fn fn, void *ctx)
{
    f->boot_fn = fn;
    f->boot_ctx = ctx;
}

void uam_fuzz_set_observer(uam_fuzz *f, uam_fuzz_observer_fn fn, void *ctx)
{
    f->obs_fn = fn;
    f->obs_ctx = ctx;
}

const char *uam_fuzz_verdict_str(uam_fuzz_verdict v)
{
    switch (v) {
    case UAM_FUZZ_OK:           return "ok";
    case UAM_FUZZ_CRASH_FAULT:  return "crash-fault";
    case UAM_FUZZ_CRASH_ORACLE: return "crash-oracle";
    case UAM_FUZZ_HANG:         return "hang";
    case UAM_FUZZ_TIMEOUT:      return "timeout";
    case UAM_FUZZ_REJECTED:     return "rejected";
    case UAM_FUZZ_CRASH_GUARD:  return "crash-guard";
    case UAM_FUZZ_CRASH_PEER:   return "crash-peer";
    }
    return "?";
}

int uam_fuzz_exit_status(uam_fuzz_verdict v)
{
    switch (v) {
    case UAM_FUZZ_OK:           return UAM_FUZZ_EXIT_OK;
    case UAM_FUZZ_CRASH_FAULT:  return UAM_FUZZ_EXIT_CRASH_FAULT;
    case UAM_FUZZ_CRASH_ORACLE: return UAM_FUZZ_EXIT_CRASH_ORACLE;
    case UAM_FUZZ_HANG:         return UAM_FUZZ_EXIT_HANG;
    case UAM_FUZZ_TIMEOUT:      return UAM_FUZZ_EXIT_TIMEOUT;
    case UAM_FUZZ_REJECTED:     return UAM_FUZZ_EXIT_REJECTED;
    case UAM_FUZZ_CRASH_GUARD:  return UAM_FUZZ_EXIT_CRASH_GUARD;
    case UAM_FUZZ_CRASH_PEER:   return UAM_FUZZ_EXIT_CRASH_PEER;
    }
    return 1;
}

bool uam_fuzz_parse_exc_classes(const char *s, unsigned *out)
{
    static const struct { const char *name; unsigned bits; } names[] = {
        { "fetch", UAM_FUZZ_EXC_FETCH }, { "load", UAM_FUZZ_EXC_LOAD },
        { "store", UAM_FUZZ_EXC_STORE }, { "align", UAM_FUZZ_EXC_ALIGN },
        { "xlate", UAM_FUZZ_EXC_XLATE }, { "trap", UAM_FUZZ_EXC_TRAP },
        { "sysreg", UAM_FUZZ_EXC_SYSREG }, { "all", UAM_FUZZ_EXC_ALL },
        { "default", UAM_FUZZ_EXC_DEFAULT }, { "none", 0 },
    };
    unsigned bits = 0;
    const char *p = s;
    while (*p) {
        size_t n = strcspn(p, ",");
        bool found = false;
        for (size_t i = 0; i < UAM_ARRAY_LEN(names); i++) {
            if (strlen(names[i].name) == n && !strncmp(p, names[i].name, n)) {
                bits |= names[i].bits;
                found = true;
            }
        }
        if (!found)
            return false;
        p += n;
        if (*p == ',')
            p++;
    }
    *out = bits;
    return true;
}

static unsigned exc_class(uam_exc_kind k)
{
    switch (k) {
    case UAM_EXC_TRAP:             return UAM_FUZZ_EXC_TRAP;
    case UAM_EXC_FETCH_FAULT:      return UAM_FUZZ_EXC_FETCH;
    case UAM_EXC_LOAD_FAULT:       return UAM_FUZZ_EXC_LOAD;
    case UAM_EXC_STORE_FAULT:      return UAM_FUZZ_EXC_STORE;
    case UAM_EXC_LOAD_MISALIGNED:
    case UAM_EXC_STORE_MISALIGNED: return UAM_FUZZ_EXC_ALIGN;
    case UAM_EXC_SYSREG:
    case UAM_EXC_HELPER:           return UAM_FUZZ_EXC_SYSREG;
    case UAM_EXC_FETCH_XLATE:
    case UAM_EXC_LOAD_XLATE:
    case UAM_EXC_STORE_XLATE:      return UAM_FUZZ_EXC_XLATE;
    }
    return 0;
}

/* ---- hooks ------------------------------------------------------------- */

/* The group a hart counts its coverage in. Coverage on one hart alone has nothing to tell
 * apart: its buckets are those of its pcs, whichever group it is in. */
static unsigned cov_group(const uam_fuzz *f, unsigned hart)
{
    return f->cfg.cov_hart ? 0 : f->group[hart];
}

/*
 * A coverage site at a boundary pc is counted here, by its hook, rather than by a COV
 * in the translated code: the hook runs before the instruction, and its hit has to be
 * counted before the map is published and the history reset. So the begin's hit goes
 * to the map it closes (INIT at boot, the previous iteration in begin-only mode), an
 * end's to the iteration it ends, and an iteration's first count is the site after
 * the begin, with an empty history. The snapshot is taken at the begin pc with its
 * hook already run, so the begin instruction there is never counted twice.
 */
static void count_marker(uam_fuzz *f, uam_cpu *cpu, uint64_t pc)
{
    if (!f->has_cov)
        return;
    /* in the processor's own history (uam_coverage_state) */
    uam_cov_state *cs = cpu->cov ? cpu->cov : &f->cov;
    for (size_t i = 0; i < f->n_marker; i++) {
        if (f->marker[i].pc == pc) {
            uint32_t a = f->marker[i].a, b = f->marker[i].b;
            uam_cov_group_ab(cov_group(f, cpu->index), cs->mask, &a, &b);
            uam_cov_count(cs, pc, a, b);
            return;
        }
    }
}

/* Where the coverage instrument goes: cfg.cov_hart, or every hart. */
static uam_brick *cov_target(const uam_fuzz *f)
{
    return f->cfg.cov_hart ? uam_hart_brick(f->cfg.cov_hart) : NULL;
}

/* A boundary or crash pc on hart h alone, or on every hart (NULL). */
static uam_status add_pc(uam_machine *m, uam_hart *h, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    return h ? uam_hart_add_pc_hook(h, pc, fn, ctx) : uam_machine_add_pc_hook(m, pc, fn, ctx);
}

static void remove_pc(uam_machine *m, uam_hart *h, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    if (h)
        uam_hart_remove_pc_hook(h, pc, fn, ctx);
    else
        uam_machine_remove_pc_hook(m, pc, fn, ctx);
}

static uam_hook_action begin_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    uam_fuzz *f = ctx;
    if (f->ph == PH_IDLE)
        return UAM_HOOK_CONTINUE;
    count_marker(f, cpu, pc);
    if (f->ph == PH_BOOT) {
        if (f->boot_arrivals++ < f->cfg.begin_skip)
            return UAM_HOOK_CONTINUE;   /* a start-up pass (begin_skip): part of INIT */
        f->at_begin = true;
        f->hit_cpu = cpu;
        return UAM_HOOK_STOP;
    }
    if (!f->n_end_pcs) {   /* begin-only: back at begin */
        f->ended = true;
        f->hit_cpu = cpu;
        return UAM_HOOK_STOP;
    }
    if (f->cfg.nested)
        f->depth++;
    return UAM_HOOK_CONTINUE;
}

static uam_hook_action end_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    uam_fuzz *f = ctx;
    if (f->ph == PH_IDLE)
        return UAM_HOOK_CONTINUE;
    count_marker(f, cpu, pc);
    if (f->ph != PH_ITER)
        return UAM_HOOK_CONTINUE;
    if (f->cfg.nested && --f->depth > 0)
        return UAM_HOOK_CONTINUE;
    f->ended = true;
    f->hit_cpu = cpu;
    return UAM_HOOK_STOP;
}

static uam_hook_action crash_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    uam_fuzz *f = ctx;
    if (f->ph != PH_ITER)
        return UAM_HOOK_CONTINUE;
    f->oracle = true;
    f->oracle_pc = pc;
    f->hit_cpu = cpu;
    return UAM_HOOK_STOP;
}

static uam_hook_action exc_hook(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    uam_fuzz *f = ctx;
    if (f->ph != PH_ITER || !(exc_class(e->kind) & f->cfg.crash_exc))
        return UAM_HOOK_CONTINUE;
    f->exc_crash = true;
    f->exc = *e;
    f->hit_cpu = cpu;
    return UAM_HOOK_STOP;
}

static uam_hook_action irq_hook(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    uam_fuzz *f = ctx;
    if (f->ph != PH_ITER || !(irq->lines & f->cfg.crash_irq_lines))
        return UAM_HOOK_CONTINUE;
    f->irq_crash = true;
    f->irq = *irq;
    f->hit_cpu = cpu;
    return UAM_HOOK_STOP;
}

/* Whether brick b is under reset domain d (sealing refused domains nesting in a cycle). */
static bool under_domain(const uam_brick *b, const uam_brick *d)
{
    while ((b = uam_reset_domain_of(b)))
        if (b == d)
            return true;
    return false;
}

/* A reset during an iteration ends it: the machine's, the harts', or a reset domain's
 * that the target hart is under (a domain of devices alone is the firmware at work). */
static void reset_hook(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)
{
    uam_fuzz *f = ctx;
    if (kind == UAM_RESET_DOMAIN && !under_domain(uam_hart_brick(uam_fuzz_hart(f)), domain))
        return;
    if (f->ph == PH_ITER) {
        f->reset = true;
        uam_machine_stop(m, 0);
    }
}

/* ---- life cycle -------------------------------------------------------- */

static void set_err(char *err, size_t n, const char *msg)
{
    if (err && n)
        snprintf(err, n, "%s", msg);
}

/* The groups (uam_fuzz_group): the fuzz target's 0. */
static void number_groups(uam_fuzz *f)
{
    f->n_groups = uam_cov_groups(f->m, f->cfg.group_by, uam_fuzz_hart(f), f->group);
}

/* A coverage instrument just placed counts by group. One group: it is as it was made. */
static uam_status cov_groups(uam_fuzz *f)
{
    return !f->cov_inst ? UAM_ERR_INVALID
         : f->n_groups < 2 || f->cfg.cov_hart ? UAM_OK
                                              : uam_coverage_set_groups(f->cov_inst, f->group);
}

unsigned uam_fuzz_group(const uam_fuzz *f, const uam_hart *h)
{
    return h && uam_machine_hart(f->m, uam_hart_index(h)) == h ? f->group[uam_hart_index(h)] : 0;
}

unsigned uam_fuzz_ngroups(const uam_fuzz *f) { return f->n_groups; }
uam_group_by uam_fuzz_grouping(const uam_fuzz *f) { return f->cfg.group_by; }

uam_fuzz *uam_fuzz_create(uam_machine *m, const uam_fuzz_config *cfg, char *err, size_t errlen)
{
    if (err && errlen)
        err[0] = '\0';
    /* A restore must undo everything an iteration did (host state outside the snapshot
     * would carry over); every iteration starts from a snapshot of it: of the machine, or
     * in a world of several machines of every machine, the others running beside m in
     * exact time (REDESIGN 21.8). */
    uam_world *w = uam_machine_world(m);
    if (uam_world_require(w, UAM_NEED_RESTORABLE | UAM_NEED_SNAPSHOT | UAM_NEED_ONE_THREAD,
                          "the fuzz harness") != UAM_OK) {
        set_err(err, errlen, uam_world_fit_error(w) ? uam_world_fit_error(w)
                                                    : "the world does not fit the fuzz harness");
        return NULL;
    }
    uint32_t map_size = cfg->map_size ? cfg->map_size : 1u << 16;
    if (map_size < 2 || (map_size & (map_size - 1))) {
        set_err(err, errlen, "the coverage map size must be a power of two");
        return NULL;
    }
    for (size_t i = 0; i < cfg->n_end_pcs; i++) {
        bool clash = cfg->end_pcs[i] == cfg->begin_pc;
        for (size_t k = 0; k < cfg->n_more_begin_pcs; k++)
            clash |= cfg->end_pcs[i] == cfg->more_begin_pcs[k];
        if (clash) {
            set_err(err, errlen, "an end pc equals a begin pc");
            return NULL;
        }
    }
    uam_fuzz *f = calloc(1, sizeof(*f));
    if (!f || !(f->map = calloc(1, map_size))
        || (cfg->n_crash_pcs && !(f->crash_pcs = malloc(sizeof(uint64_t) * cfg->n_crash_pcs)))
        || (cfg->n_end_pcs && !(f->end_pcs = malloc(sizeof(uint64_t) * cfg->n_end_pcs)))
        || !(f->begin_pcs = malloc(sizeof(uint64_t) * (1 + cfg->n_more_begin_pcs)))) {
        if (f) {
            free(f->map);
            free(f->crash_pcs);
            free(f->end_pcs);
        }
        free(f);
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    f->m = m;
    f->peer = -1;
    f->exc_hook_id = f->irq_hook_id = f->reset_hook_id = -1;
    f->cfg = *cfg;
    f->cfg.map_size = map_size;
    if (!f->cfg.iter_insns)
        f->cfg.iter_insns = UAM_FUZZ_DEFAULT_ITER_INSNS;
    if (uam_world_nmachines(w) > 1) {
        f->w = w;
        while (uam_world_machine(w, f->ti) != m)
            f->ti++;
        f->iter_time = cfg->iter_time ? cfg->iter_time
                                      : uam_machine_world_span(m, f->cfg.iter_insns);
        /* an iteration ends at the first stop in world time: m's end, or another's stop */
        uam_world_set_end(w, UAM_WORLD_END_FIRST);
    }
    if (cfg->n_crash_pcs)
        memcpy(f->crash_pcs, cfg->crash_pcs, sizeof(uint64_t) * cfg->n_crash_pcs);
    f->cfg.crash_pcs = f->crash_pcs;
    /* One hook per distinct end pc: a duplicate would close two levels at once. */
    for (size_t i = 0; i < cfg->n_end_pcs; i++) {
        bool dup = false;
        for (size_t k = 0; k < f->n_end_pcs; k++)
            dup |= f->end_pcs[k] == cfg->end_pcs[i];
        if (!dup)
            f->end_pcs[f->n_end_pcs++] = cfg->end_pcs[i];
    }
    f->cfg.end_pcs = f->end_pcs;
    f->cfg.n_end_pcs = f->n_end_pcs;
    /* Likewise one hook per distinct begin pc, cfg.begin_pc first. */
    f->begin_pcs[f->n_begin_pcs++] = cfg->begin_pc;
    for (size_t i = 0; i < cfg->n_more_begin_pcs; i++) {
        bool dup = false;
        for (size_t k = 0; k < f->n_begin_pcs; k++)
            dup |= f->begin_pcs[k] == cfg->more_begin_pcs[i];
        if (!dup)
            f->begin_pcs[f->n_begin_pcs++] = cfg->more_begin_pcs[i];
    }
    f->cfg.more_begin_pcs = f->begin_pcs + 1;
    f->cfg.n_more_begin_pcs = f->n_begin_pcs - 1;
    uam_cov_state_init(&f->cov, f->map, map_size, &cfg->history);
    f->cov.skip_repeat = cfg->skip_repeats;
    f->touched.cap = map_size < TOUCHED_CAP ? map_size : TOUCHED_CAP;
    f->touched.idx = malloc(sizeof(uint32_t) * f->touched.cap);
    if (!f->touched.idx) {
        uam_fuzz_destroy(f);
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    f->cov.touched = &f->touched;
    f->uninit = uam_machine_find_instrument_type(m, "uninit");
    if (f->uninit) {
        f->seen = calloc((map_size + 7) / 8, 1);
        f->map_save = malloc(map_size);
        f->touched_save = malloc(sizeof(uint32_t) * f->touched.cap);
        if (!f->seen || !f->map_save || !f->touched_save) {
            set_err(err, errlen, "out of memory");
            uam_fuzz_destroy(f);
            return NULL;
        }
        set_digest(m, true);
    }
    f->ncpus = uam_machine_ncpus(m);
    f->snap_last_pc = malloc(sizeof(uint64_t) * f->ncpus);
    f->group = malloc(sizeof(*f->group) * f->ncpus);
    if (!f->snap_last_pc || !f->group) {
        uam_fuzz_destroy(f);
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    for (unsigned i = 0; i < f->ncpus; i++)
        f->snap_last_pc[i] = UAM_COV_NO_PC;
    f->scheme = "none";

    const uam_hart *named[] = { cfg->hart, cfg->crash_pc_hart, cfg->cov_hart };
    for (size_t k = 0; k < UAM_ARRAY_LEN(named); k++) {
        bool of_m = !named[k];
        for (unsigned i = 0; !of_m && i < f->ncpus; i++)
            of_m = uam_machine_hart(m, i) == named[k];
        if (!of_m) {
            uam_fuzz_destroy(f);
            set_err(err, errlen, "a hart of the fuzz configuration is not of the machine");
            return NULL;
        }
    }

    number_groups(f);
    if (f->n_groups > UAM_FUZZ_GROUPS_MAX) {
        if (err && errlen)
            snprintf(err, errlen, "%u groups, one for each hart: a fuzz peer is told a group in 8 "
                     "bits, so at most %u (group by ISA, or by shared)", f->n_groups,
                     UAM_FUZZ_GROUPS_MAX);
        uam_fuzz_destroy(f);
        return NULL;
    }

    /* Every processor's arrivals (the named hart's, where one is named), exceptions and
     * interrupts count. */
    uam_status st = UAM_OK;
    for (size_t i = 0; st == UAM_OK && i < f->n_begin_pcs; i++)
        st = add_pc(m, cfg->hart, f->begin_pcs[i], begin_hook, f);
    for (size_t i = 0; st == UAM_OK && i < f->n_end_pcs; i++)
        st = add_pc(m, cfg->hart, f->end_pcs[i], end_hook, f);
    for (size_t i = 0; st == UAM_OK && i < cfg->n_crash_pcs; i++)
        st = add_pc(m, cfg->crash_pc_hart, cfg->crash_pcs[i], crash_hook, f);
    if (st != UAM_OK) {
        uam_fuzz_destroy(f);
        set_err(err, errlen, "cannot install the boundary hooks");
        return NULL;
    }
    f->exc_hook_id = uam_machine_add_exc_hook(m, exc_hook, f);
    if (cfg->crash_irq_lines)
        f->irq_hook_id = uam_machine_add_irq_hook(m, irq_hook, f);
    if (f->exc_hook_id < 0 || (cfg->crash_irq_lines && f->irq_hook_id < 0)) {
        uam_fuzz_destroy(f);
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    if ((f->reset_hook_id = uam_machine_add_reset_hook(m, reset_hook, f)) < 0) {
        uam_fuzz_destroy(f);
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    return f;
}

void uam_fuzz_destroy(uam_fuzz *f)
{
    if (!f)
        return;
    uam_machine *m = f->m;
    for (size_t i = 0; i < f->n_begin_pcs; i++)
        remove_pc(m, f->cfg.hart, f->begin_pcs[i], begin_hook, f);
    for (size_t i = 0; i < f->n_end_pcs; i++)
        remove_pc(m, f->cfg.hart, f->end_pcs[i], end_hook, f);
    for (size_t i = 0; i < f->cfg.n_crash_pcs; i++)
        remove_pc(m, f->cfg.crash_pc_hart, f->crash_pcs[i], crash_hook, f);
    uam_machine_remove_exc_hook(m, f->exc_hook_id);   /* only its own: a board's stay */
    uam_machine_remove_irq_hook(m, f->irq_hook_id);
    uam_machine_remove_reset_hook(m, f->reset_hook_id);   /* only its own: a board's stay */
    if (f->cov_inst)
        uam_instrument_remove(f->cov_inst);
    uam_instrument_remove(f->cmp_inst);
    uam_cmp_state_destroy(f->cmp);
    mem_disarm(&f->mem, m);
    events_close(f);
    free(f->snap_last_pc);
    free(f->group);
    if (f->snap)
        uam_snapshot_forget(m, f->snap);
    uam_snapshot_free(f->snap);
    if (f->wsnap)
        uam_world_snapshot_forget(f->w, f->wsnap);
    uam_world_snapshot_free(f->wsnap);
    for (size_t i = 0; i < f->n_routes; i++)
        free(f->routes[i].name);
    free(f->routes);
    free(f->crash_pcs);
    free(f->end_pcs);
    free(f->begin_pcs);
    free(f->marker);
    free(f->hits);
    free(f->touched.idx);
    free(f->map);
    free(f->seen);
    free(f->map_save);
    free(f->touched_save);
    free(f->uninit_seen);
    if (f->uninit) {
        uam_uninit_disarm(f->uninit);
        set_digest(m, false);
    }
    free(f);
}

static void name_scheme(uam_fuzz *f, const char *scheme)
{
    snprintf(f->scheme_buf, sizeof(f->scheme_buf), "%s", scheme ? scheme : "sites");
    f->scheme = f->scheme_buf;
}

static bool is_begin(const uam_fuzz *f, uint64_t pc)
{
    for (size_t i = 0; i < f->n_begin_pcs; i++)
        if (f->begin_pcs[i] == pc)
            return true;
    return false;
}

static bool is_boundary(const uam_fuzz *f, uint64_t pc)
{
    if (is_begin(f, pc))
        return true;
    for (size_t i = 0; i < f->n_end_pcs; i++)
        if (f->end_pcs[i] == pc)
            return true;
    return false;
}

/* No coverage pass (a new one replaces the old). */
static void drop_coverage(uam_fuzz *f)
{
    if (f->cov_inst)
        uam_instrument_remove(f->cov_inst);
    f->cov_inst = NULL;
}

uam_status uam_fuzz_set_sites(uam_fuzz *f, const uam_cov_site *sites, size_t n,
                              const char *scheme, char *err, size_t errlen)
{
    if (f->booted)
        return UAM_ERR_INVALID;
    /* Boundary sites go to the hooks (count_marker), the rest to the coverage pass. */
    uam_cov_site *body = n ? malloc(sizeof(*body) * n) : NULL;
    uam_cov_site *marker = n ? malloc(sizeof(*marker) * n) : NULL;
    if (n && (!body || !marker)) {
        free(body);
        free(marker);
        set_err(err, errlen, "out of memory");
        return UAM_ERR_NOMEM;
    }
    size_t n_body = 0, n_marker = 0;
    for (size_t i = 0; i < n; i++) {
        if (is_boundary(f, sites[i].pc))
            marker[n_marker++] = sites[i];
        else
            body[n_body++] = sites[i];
    }
    free(f->marker);
    f->marker = marker;
    f->n_marker = n_marker;
    /* With only boundary sites there is no pass at all. */
    drop_coverage(f);
    uam_status st = UAM_OK;
    if (n_body) {
        f->cov_inst = uam_coverage_create(f->m, "fuzz-cov", cov_target(f), body, n_body, &f->cov, err,
                                          errlen);
        st = cov_groups(f);
    }
    free(body);
    f->has_cov = st == UAM_OK && n;
    if (!f->has_cov)
        f->n_marker = 0;
    name_scheme(f, f->has_cov ? scheme : "none");
    return st;
}

uam_status uam_fuzz_set_block_coverage(uam_fuzz *f)
{
    if (f->booted)
        return UAM_ERR_INVALID;
    drop_coverage(f);
    f->cov_inst = uam_coverage_create_blocks(f->m, "fuzz-cov", cov_target(f), &f->cov, NULL);
    uam_status st = cov_groups(f);
    f->has_cov = st == UAM_OK;
    name_scheme(f, f->has_cov ? "blocks" : "none");
    return st;
}

uam_status uam_fuzz_set_block_coverage_ex(uam_fuzz *f, const uam_cov_block_opts *o,
                                          const char *scheme)
{
    if (f->booted)
        return UAM_ERR_INVALID;
    uam_cov_block_opts opts = *o;
    if (!opts.mask)
        opts.mask = f->cfg.map_size - 1;
    drop_coverage(f);
    f->cov_inst = uam_coverage_create_blocks(f->m, "fuzz-cov", cov_target(f), &f->cov, &opts);
    uam_status st = cov_groups(f);
    f->has_cov = st == UAM_OK;
    name_scheme(f, f->has_cov ? (scheme ? scheme : "blocks") : "none");
    return st;
}

/* ---- routes ------------------------------------------------------------ */

uam_status uam_fuzz_add_route(uam_fuzz *f, const char *name, uam_fuzz_deliver_fn fn, void *ctx)
{
    if (!name || !fn)
        return UAM_ERR_INVALID;
    for (size_t i = 0; i < f->n_routes; i++)
        if (!strcmp(f->routes[i].name, name))
            return UAM_ERR_INVALID;
    route *nr = realloc(f->routes, sizeof(*nr) * (f->n_routes + 1));
    if (!nr)
        return UAM_ERR_NOMEM;
    f->routes = nr;
    char *nm = strdup(name);
    if (!nm)
        return UAM_ERR_NOMEM;
    f->routes[f->n_routes++] = (route){ .name = nm, .fn = fn, .ctx = ctx };
    return UAM_OK;
}

uam_status uam_fuzz_mmio_deliver(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    uam_mmio_input_set(ctx, data, len);
    return UAM_OK;
}

/* Copy bytes to the route's guest memory: its space, a page at a time through its hart's
 * translation (none without a hart). */
static uam_status write_virt(const mem_route *r, uint64_t va, const uint8_t *data, size_t len)
{
    uam_cpu *cpu = r->hart ? uam_hart_cpu(r->hart) : NULL;
    uam_space *sp = r->space;
    while (len) {
        uint64_t pa = va;
        unsigned shift = 0;
        if (cpu && cpu->isa->translate) {
            uam_xlate xl = { 0 };
            if (cpu->isa->translate(cpu, va, UAM_XLATE_STORE, &xl) != UAM_OK)
                return UAM_ERR_XLATE;
            pa = xl.paddr;
            shift = xl.page_shift;
        }
        size_t chunk = (size_t)uam_page_room(va, shift);
        if (chunk > len)
            chunk = len;
        uam_status st = uam_space_dma_write(sp, NULL, pa, data, chunk);
        if (st != UAM_OK)
            return st;
        va += chunk;
        data += chunk;
        len -= chunk;
    }
    return UAM_OK;
}

/* A redzone of the input buffer: a guard in the space the buffer is written in, in the
 * route's guard set (placed with the first). */
static int arm_zone(mem_route *r, uam_machine *m, const char *name, uint64_t lo, uint64_t hi,
                    unsigned dir)
{
    char err[256] = "cannot place the guard set (see the log)";
    if (!r->zones)
        r->zones = uam_guard_set_create(m, "fuzz-redzones", uam_space_brick(r->space));
    uam_guard_spec g = { .addr = lo, .len = hi - lo, .dir = dir, .action = UAM_GUARD_STOP,
                         .name = name };
    if (r->hart != uam_space_hart(r->space)) {
        /* A guard's virtual range is the space's first hart's: the route's hart (or none)
         * maps it otherwise, so the zone goes in as the physical range it maps to. */
        g.phys = true;
        uam_cpu *cpu = r->hart ? uam_hart_cpu(r->hart) : NULL;
        for (uint64_t va = lo; cpu && cpu->isa->translate && va < hi;) {
            uam_xlate xl = { 0 };
            if (cpu->isa->translate(cpu, va, UAM_XLATE_DEBUG, &xl) != UAM_OK
                || (va != lo && xl.paddr != g.addr + (va - lo))) {
                uam_log(UAM_LOG_ERROR, "fuzz", "cannot arm the %s redzone [0x%llx, 0x%llx): %s "
                        "does not map it to one physical range", name, (unsigned long long)lo,
                        (unsigned long long)hi, uam_brick_name(uam_hart_brick(r->hart)));
                return -1;
            }
            if (va == lo)
                g.addr = xl.paddr;
            va += uam_page_room(va, xl.page_shift);
        }
    }
    int id = r->zones ? uam_guard_add(r->zones, &g, err, sizeof(err)) : -1;
    if (id < 0)
        uam_log(UAM_LOG_ERROR, "fuzz", "cannot arm the %s redzone [0x%llx, 0x%llx): %s", name,
                (unsigned long long)lo, (unsigned long long)hi, err);
    return id;
}

static void disarm(mem_route *r, int *id)
{
    if (*id > 0)
        uam_guard_remove(r->zones, *id);
    *id = 0;
}

/* Every zone off, and the route's guard set taken off. */
static void mem_disarm(mem_route *r, uam_machine *m)
{
    (void)m;
    disarm(r, &r->before_id);
    disarm(r, &r->after_id);
    disarm(r, &r->abs_id);
    uam_instrument_remove(r->zones);
    r->zones = NULL;
}

/* The input's legitimate extent: its length, or what its length field says. false: the
 * field is not in the input (no after zone this time). */
static bool extent(const mem_route *r, uam_machine *m, const uint8_t *data, size_t len,
                   uint64_t *L)
{
    if (!r->extent) {
        *L = len;
        return true;
    }
    if (r->ext_off + r->ext_sz > len)
        return false;
    (void)m;
    bool be = r->ext_order == ORDER_BE
           || (r->ext_order == ORDER_CPU && r->big);
    uint64_t field = 0;
    for (unsigned i = 0; i < r->ext_sz; i++)
        field |= (uint64_t)data[r->ext_off + i] << (be ? 8 * (r->ext_sz - 1 - i) : 8 * i);
    int64_t v = (int64_t)field + r->ext_delta;
    uint64_t floor = r->ext_off + r->ext_sz;
    *L = v < (int64_t)floor ? floor : (uint64_t)v;
    return true;
}

/* Arm this input's redzones (see mem_route). */
static uam_status arm_zones(mem_route *r, uam_machine *m, const uint8_t *data, size_t len)
{
    if (r->before_dir && r->before_id <= 0
        && (r->before_id = arm_zone(r, m, "mem-before", r->addr - r->before_n, r->addr,
                                    r->before_dir)) < 0)
        return UAM_ERR_INVALID;
    if (r->abs && r->abs_id <= 0
        && (r->abs_id = arm_zone(r, m, "mem-abs", r->abs_addr, r->abs_addr + r->abs_n,
                                 UAM_GUARD_READ)) < 0)
        return UAM_ERR_INVALID;
    if (!r->after_dir)
        return UAM_OK;
    uint64_t L, hi = r->max + r->after_n;
    if (!extent(r, m, data, len, &L) || L >= hi) {
        disarm(r, &r->after_id);
        return UAM_OK;
    }
    if (r->after_id > 0 && r->after_lo == r->addr + L && r->after_hi == r->addr + hi)
        return UAM_OK;   /* the same zone as last time */
    disarm(r, &r->after_id);
    r->after_lo = r->addr + L;
    r->after_hi = r->addr + hi;
    r->after_id = arm_zone(r, m, "mem-after", r->after_lo, r->after_hi, r->after_dir);
    return r->after_id < 0 ? UAM_ERR_INVALID : UAM_OK;
}

static uam_status mem_deliver(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    mem_route *r = ctx;
    if (len > r->max && r->reject)
        return UAM_ERR_REJECTED;
    if (len > r->max)
        len = (size_t)r->max;
    uam_status st = write_virt(r, r->addr, data, len);
    if (st == UAM_OK && r->has_len) {
        uint8_t w[4];
        bool be = r->big;
        for (int i = 0; i < 4; i++)
            w[i] = (uint8_t)((uint32_t)len >> (be ? 24 - 8 * i : 8 * i));
        st = write_virt(r, r->len_addr, w, 4);
    }
    if (st == UAM_OK)
        st = arm_zones(r, m, data, len);
    return st;
}

static bool parse_u64(const char *s, size_t n, uint64_t *out)
{
    char buf[32];
    if (!n || n >= sizeof(buf))
        return false;
    memcpy(buf, s, n);
    buf[n] = '\0';
    char *end;
    *out = strtoull(buf, &end, 0);
    return *end == '\0';
}

/* "", ":r", ":w" or ":rw" (default rw) at s[0..n). */
static bool parse_dir(const char *s, size_t n, unsigned *dir)
{
    if (n == 0 || (n == 3 && !strncmp(s, ":rw", 3)))
        *dir = UAM_GUARD_RW;
    else if (n == 2 && !strncmp(s, ":r", 2))
        *dir = UAM_GUARD_READ;
    else if (n == 2 && !strncmp(s, ":w", 2))
        *dir = UAM_GUARD_WRITE;
    else
        return false;
    return true;
}

/* @OFF:SZ[:le|:be][+D|-D] (the extent field) */
static bool parse_extent(mem_route *r, const char *s, size_t n, bool orders)
{
    const char *end = s + n;
    char *e;
    if (*s != '@')
        return false;
    r->ext_off = strtoull(s + 1, &e, 0);
    if (e == s + 1 || *e != ':')
        return false;
    r->ext_sz = (unsigned)strtoul(e + 1, &e, 0);
    if (r->ext_sz != 1 && r->ext_sz != 2 && r->ext_sz != 4 && r->ext_sz != 8)
        return false;
    r->ext_order = ORDER_CPU;
    if (orders && e + 3 <= end && (!strncmp(e, ":le", 3) || !strncmp(e, ":be", 3))) {
        r->ext_order = e[1] == 'l' ? ORDER_LE : ORDER_BE;
        e += 3;
    }
    if (e < end && (*e == '+' || *e == '-'))
        r->ext_delta = (int64_t)strtoll(e, &e, 0);
    r->extent = true;
    return e == end;
}

static bool parse_mem(mem_route *r, const char *spec)
{
    *r = (mem_route){ .max = 4096 };
    size_t n = strcspn(spec, ",");
    if (!parse_u64(spec, n, &r->addr))
        return false;
    for (const char *p = spec + n; *p == ',';) {
        p++;
        n = strcspn(p, ",");
        size_t k = strcspn(p, ":,");   /* the option's value ends at a direction */
        if (k > n)
            k = n;
        if (n > 4 && !strncmp(p, "len=", 4)) {
            if (!parse_u64(p + 4, n - 4, &r->len_addr))
                return false;
            r->has_len = true;
        } else if (n > 4 && !strncmp(p, "max=", 4)) {
            if (!parse_u64(p + 4, n - 4, &r->max))
                return false;
        } else if (n == 6 && !strncmp(p, "reject", 6)) {
            r->reject = true;
        } else if (k > 7 && !strncmp(p, "before=", 7)) {
            /* before=N[:DIR]: a redzone of N bytes in front of the buffer */
            if (!parse_u64(p + 7, k - 7, &r->before_n) || !r->before_n || r->before_n > r->addr
                || !parse_dir(p + k, n - k, &r->before_dir))
                return false;
        } else if (k >= 5 && !strncmp(p, "after", 5) && (k == 5 || p[5] == '=')) {
            /* after[=N][:DIR]: a redzone from the input's extent to N bytes past the buffer */
            if ((k > 5 && !parse_u64(p + 6, k - 6, &r->after_n))
                || !parse_dir(p + k, n - k, &r->after_dir))
                return false;
        } else if (n > 7 && !strncmp(p, "extent=", 7)) {
            if (!parse_extent(r, p + 7, n - 7, true))
                return false;
        } else if (n == 5 && !strncmp(p, "guard", 5)) {
            r->after_dir = UAM_GUARD_READ;            /* older form of after:r */
        } else if (n > 6 && !strncmp(p, "guard=", 6)) {
            /* older form of after:r,extent=@OFF:SZ[+-D] (the field in the CPU's order) */
            if (!parse_extent(r, p + 6, n - 6, false))
                return false;
            r->after_dir = UAM_GUARD_READ;
        } else if (n > 9 && !strncmp(p, "guardabs=", 9)) {
            /* guardabs=ADDR:N - a fixed read redzone at absolute [ADDR, ADDR+N) */
            char *e;
            r->abs_addr = strtoull(p + 9, &e, 0);
            if (*e != ':')
                return false;
            r->abs_n = strtoull(e + 1, &e, 0);
            if (r->abs_n == 0 || e != p + n)
                return false;
            r->abs = true;
        } else {
            return false;
        }
        p += n;
    }
    return !r->extent || r->after_dir;   /* an extent only places the after zone */
}

/* ---- the events: route (events_route) ---- */

size_t uam_fuzz_events(const uint8_t *data, size_t len, uam_input_event *ev, size_t max)
{
    const size_t n = len / UAM_INPUT_EVENT_SIZE + (len % UAM_INPUT_EVENT_SIZE != 0);
    for (size_t i = 0; i < n && i < max; i++) {
        const size_t at = i * UAM_INPUT_EVENT_SIZE;
        uint8_t b[UAM_INPUT_EVENT_SIZE] = { 0 };   /* what a last record lacks reads as 0 */
        memcpy(b, data + at, len - at < sizeof(b) ? len - at : sizeof(b));
        b[1] = (uint8_t)(1 + (b[1] - 1u) % 4);   /* 1..4 are themselves, 0 is 4 */
        uam_input_decode(b, sizeof(b), &ev[i], 1);
        if (ev[i].kind == UAM_INPUT_KEY || ev[i].kind == UAM_INPUT_BUTTON)
            ev[i].value = b[4] & 1;
    }
    return n;
}

/* The timer for the record at r->at, `every` after `when`, the tick of the one before; a tick
 * past the time horizon never comes. */
static void events_next(events_route *r, uam_machine *m, uint64_t when)
{
    if (r->at < r->len && when < UAM_SCHED_TIME_MAX && r->every < UAM_SCHED_TIME_MAX - when)
        uam_clock_arm(uam_machine_clock(m), &r->t, when + r->every);
}

static void events_fire(void *ctx)
{
    uam_fuzz *f = ctx;
    events_route *r = &f->ev;
    uam_input_event ev;
    uam_fuzz_events(r->data + r->at, r->len - r->at, &ev, 1);
    r->at += UAM_INPUT_EVENT_SIZE;
    uam_input_push(r->in, &ev, 1);   /* (a full queue: this one is lost, the rest keep their ticks) */
    events_next(r, f->m, r->t.when);
}

/* What keeps an input from being exactly its events at their ticks, in why; false: nothing. */
static bool events_refused(const uam_fuzz *f, const uam_input *in, char *why, size_t n)
{
    const uam_brick *b = &in->backend.brick;
    if (!strcmp(b->type->type, "input-script"))
        snprintf(why, n, "a script feeds it; open it with --input tool");
    else if (strcmp(b->type->type, "input-tool") != 0)
        snprintf(why, n, "a source of its own feeds it (%s); only a tool's stream takes a fuzz "
                 "input (--input tool)", b->type->type);
    else if (!in->backend.taker || !in->backend.taker->machine)
        snprintf(why, n, "no device of a machine takes it");
    else if (in->backend.taker->machine != f->m)
        snprintf(why, n, "machine %s takes it, not the machine under test (%s): an input reaches "
                 "the machine under test, which may pass it on over the board's links",
                 uam_machine_name(in->backend.taker->machine), uam_machine_name(f->m));
    else if (in->backend.gate)
        snprintf(why, n, "a recorder or a replay holds it: an input's events would not enter at "
                 "their ticks");
    else if (in->held)
        snprintf(why, n, "it is held (uam_input_hold): nothing entered reaches the guest, and no "
                 "restore takes it back");
    else
        return false;
    return true;
}

static uam_status events_deliver(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    uam_fuzz *f = ctx;
    events_route *r = &f->ev;
    if (__builtin_expect(r->in->backend.gate != NULL || r->in->held, 0)) {   /* since the selection */
        char why[300];
        events_refused(f, r->in, why, sizeof(why));
        uam_log(UAM_LOG_ERROR, "fuzz", "events:/%s: %s", uam_brick_name(&r->in->backend.brick), why);
        return UAM_ERR_ILLEGAL;
    }
    uam_input_event ev[64];
    if (!r->every) {
        while (len) {
            size_t n = uam_fuzz_events(data, len, ev, UAM_ARRAY_LEN(ev));
            n = n < UAM_ARRAY_LEN(ev) ? n : UAM_ARRAY_LEN(ev);
            if (uam_input_push(r->in, ev, n) < n)
                return UAM_ERR_REJECTED;   /* more than fit at one tick */
            const size_t bytes = n * UAM_INPUT_EVENT_SIZE;
            data += bytes < len ? bytes : len;
            len -= bytes < len ? bytes : len;
        }
        return UAM_OK;
    }
    if (!len)
        return UAM_OK;
    r->data = data;
    r->len = len;
    r->at = UAM_INPUT_EVENT_SIZE;
    uam_fuzz_events(data, len, ev, 1);
    uam_input_push(r->in, ev, 1);
    events_next(r, m, uam_clock_now(uam_machine_clock(m)));
    return UAM_OK;
}

/* What did not enter never will: as an iteration ends. */
static void events_drop(uam_fuzz *f)
{
    if (f->ev.in)
        uam_clock_cancel(uam_machine_clock(f->m), &f->ev.t);
}

static void events_close(uam_fuzz *f)
{
    events_drop(f);
    f->ev = (events_route){ 0 };
}

/* "events:/STREAM[,every=TICKS]" selected; false: why not, in err. */
static bool events_select(uam_fuzz *f, const char *spec, char *err, size_t errlen)
{
    const char *path = spec + strlen("events:");
    const size_t n = strcspn(path, ",");
    char name[UAM_NAME_MAX + 2], why[400];
    uint64_t every = 0;
    if (path[0] != '/' || n < 2 || n >= sizeof(name)
        || (path[n] && (strncmp(path + n, ",every=", 7) != 0
                        || !parse_u64(path + n + 7, strlen(path + n + 7), &every) || !every
                        || path[n + 7] < '0' || path[n + 7] > '9'))) {
        set_err(err, errlen, "expected events:/STREAM[,every=TICKS] (TICKS: at least 1 of the "
                             "machine's clock's; without it every event enters at the begin)");
        return false;
    }
    memcpy(name, path, n);
    name[n] = '\0';
    uam_input *in = uam_brick_input(uam_world_find(uam_machine_world(f->m), name));
    if (!in)
        snprintf(why, sizeof(why), "there is no input stream of that name (--input tool opens "
                 "/input)");
    if (!in || events_refused(f, in, why, sizeof(why))) {
        if (err && errlen)
            snprintf(err, errlen, "events:%s: %s", name, why);
        return false;
    }
    events_close(f);
    f->ev.in = in;
    f->ev.every = every;
    uam_timer_init(&f->ev.t, events_fire, f);
    f->deliver = events_deliver;
    f->deliver_ctx = f;
    return true;
}

uam_status uam_fuzz_select_route(uam_fuzz *f, const char *spec, char *err, size_t errlen)
{
    if (err && errlen)
        err[0] = '\0';
    f->fixup = NULL;
    f->fixup_ctx = NULL;
    if (!strncmp(spec, "mem:", 4)) {
        mem_route r;
        char text[512], e[300];
        uam_name_sel sel;
        uam_name_where where;
        if (strlen(spec + 4) >= sizeof(text)) {
            set_err(err, errlen, "the mem: route is too long");
            return UAM_ERR_INVALID;
        }
        strcpy(text, spec + 4);
        if (!uam_name_take(text, UAM_SEL_HART | UAM_SEL_SPACE, &sel, e, sizeof(e))) {
            set_err(err, errlen, e);
            return UAM_ERR_INVALID;
        }
        const bool named = sel.hart[0] || sel.space[0];
        if (named && !uam_name_select(f->m, &sel, &where, e, sizeof(e))) {
            set_err(err, errlen, e);
            return UAM_ERR_INVALID;
        }
        if (!parse_mem(&r, text)) {
            set_err(err, errlen, "expected mem:ADDR[,len=ADDR][,max=N][,reject][,before=N[:DIR]]"
                                 "[,after[=N][:DIR]][,extent=@OFF:SZ[:le|:be][+-D]][,hart=NAME]"
                                 "[,space=NAME] (DIR: r, w, rw; extent needs after)");
            return UAM_ERR_INVALID;
        }
        if (named && uam_brick_machine(uam_space_brick(where.space)) != f->m) {
            snprintf(e, sizeof(e), "the mem: route's %s is of machine %s, not of the machine under "
                     "test (%s): an input reaches the machine under test, which may pass it on "
                     "over the board's links", sel.hart[0] ? "hart" : "space",
                     uam_machine_name(uam_brick_machine(uam_space_brick(where.space))),
                     uam_machine_name(f->m));
            set_err(err, errlen, e);
            return UAM_ERR_INVALID;
        }
        if (named) {
            r.hart = where.xlate;
            r.space = where.space;
            r.big = uam_hart_big_endian(r.hart ? r.hart : uam_fuzz_hart(f));
        } else {
            r.hart = uam_fuzz_hart(f);
            r.space = uam_hart_space(r.hart);
            r.big = uam_hart_big_endian(r.hart);
        }
        mem_disarm(&f->mem, f->m);
        events_close(f);
        f->mem = r;
        f->deliver = mem_deliver;
        f->deliver_ctx = &f->mem;
        return UAM_OK;
    }
    /* Another route: the mem: route's redzones go. MACHINE/NAME: an input of the machine under
     * test (another machine's is not built: an input put into a machine that waits does not
     * wake it on the world's runner). */
    mem_disarm(&f->mem, f->m);
    if (!strncmp(spec, "events:", 7))
        return events_select(f, spec, err, errlen) ? UAM_OK : UAM_ERR_INVALID;
    const char *slash = strchr(spec, '/');
    if (slash && f->w) {
        const size_t ml = (size_t)(slash - spec);
        if (strlen(uam_machine_name(f->m)) != ml || strncmp(spec, uam_machine_name(f->m), ml)) {
            if (err && errlen)
                snprintf(err, errlen, "input route '%s': a route into machine %.*s, not the "
                         "machine under test (%s), is not built (an input put into a machine "
                         "that waits does not wake it); the machine under test may pass the "
                         "input on over the board's links", spec, (int)ml, spec,
                         uam_machine_name(f->m));
            return UAM_ERR_INVALID;
        }
        spec = slash + 1;
    }
    for (size_t i = 0; i < f->n_routes; i++) {
        if (!strcmp(f->routes[i].name, spec)) {
            events_close(f);
            f->deliver = f->routes[i].fn;
            f->deliver_ctx = f->routes[i].ctx;
            return UAM_OK;
        }
    }
    const uam_machine_input *in = uam_machine_find_input(f->m, spec);
    if (in) {
        events_close(f);
        f->deliver = in->fn;
        f->deliver_ctx = in->ctx;
        f->fixup = in->fixup;
        f->fixup_ctx = in->fixup_ctx;
        return UAM_OK;
    }
    if (err && errlen) {
        int k = snprintf(err, errlen, "unknown input route '%s' (known: mem:ADDR, "
                         "events:/STREAM", spec);
        for (size_t i = 0; i < f->n_routes && k > 0 && (size_t)k < errlen; i++)
            k += snprintf(err + k, errlen - (size_t)k, ", %s", f->routes[i].name);
        for (uint32_t i = 0; i < uam_machine_ninputs(f->m) && k > 0 && (size_t)k < errlen; i++)
            k += snprintf(err + k, errlen - (size_t)k, ", %s", uam_machine_input_at(f->m, i)->name);
        if (k > 0 && (size_t)k < errlen)
            snprintf(err + k, errlen - (size_t)k, ")");
    }
    return UAM_ERR_INVALID;
}

/* ---- running ----------------------------------------------------------- */

static void clear_flags(uam_fuzz *f)
{
    f->at_begin = f->ended = f->oracle = f->reset = f->exc_crash = f->irq_crash = false;
    f->depth = 1;   /* an iteration starts inside its begin */
}

/* ---- a world of several machines (REDESIGN 21.8) -------------------------------------- */

/* Machine i stopped as a machine that finished does: by request or halt, status 0. The run
 * goes on without it. */
static bool peer_finished(const uam_fuzz *f, unsigned i)
{
    const uam_stop_reason why = uam_world_reason(f->w, i);
    return (why == UAM_STOP_REQUEST || why == UAM_STOP_HALT)
        && uam_machine_stop_status(uam_world_machine(f->w, i)) == 0;
}

/*
 * Run the world until the machine under test has retired `budget` instructions (0: no
 * budget), reaches world time `until`, or a run of the world ends: how it ended, for m, as
 * uam_machine_run would say it of m alone. Another machine that stopped first (in world
 * time) and did not finish sets f->peer (UAM_STOP_NONE returned). m waiting when the run
 * ends (every machine waits, or the bound came while it waited): UAM_STOP_DEADLOCK; m
 * running at the bound: UAM_STOP_TIME_LIMIT.
 */
static uam_stop_reason world_iter(uam_fuzz *f, uint64_t budget, uint64_t until)
{
    uam_world *w = f->w;
    uam_machine *m = f->m;
    const uint64_t ic0 = uam_machine_icount(m);
    f->peer = -1;
    for (;;) {
        uint64_t left = 0;
        if (budget) {
            const uint64_t ran = uam_machine_icount(m) - ic0;
            if (ran >= budget)
                return UAM_STOP_INSN_LIMIT;
            left = budget - ran;
        }
        bool done;
        const bool ended = uam_world_step_until(w, f->ti, left, until, &done);
        if (f->aborted || uam_world_stopped(w, NULL))
            return UAM_STOP_REQUEST;
        if (done)
            return UAM_STOP_INSN_LIMIT;
        const int by = uam_world_ended_by(w);
        const uam_stop_reason own = uam_world_reason(w, f->ti);
        if (by >= 0 && (unsigned)by != f->ti) {
            if (!peer_finished(f, (unsigned)by)) {
                f->peer = by;
                return UAM_STOP_NONE;
            }
            if (own == UAM_STOP_NONE)
                continue;   /* it finished: the run goes on without it */
        }
        if (own != UAM_STOP_NONE)
            return own;
        if (!ended)
            return uam_machine_world_time(m) < until ? UAM_STOP_DEADLOCK : UAM_STOP_TIME_LIMIT;
        return UAM_STOP_DEADLOCK;   /* every machine waits */
    }
}

/* The begin snapshot back, before an input: every machine something reached since (a world
 * of several machines), or the machine. */
static uam_status restore_begin(uam_fuzz *f)
{
    if (!f->w)
        return uam_snapshot_restore(f->m, f->snap);
    unsigned n = 0;
    const uam_status st = f->full_restore ? uam_world_snapshot_restore(f->w, f->wsnap)
                                          : uam_world_snapshot_restore_changed(f->w, f->wsnap, &n);
    if (st == UAM_OK) {
        if (f->full_restore)
            n = uam_world_nmachines(f->w);
        f->full_restore = false;
        f->stats.machines_restored += n;
        f->stats.machines_kept += uam_world_nmachines(f->w) - n;
    }
    return st;
}

/* Run one iteration: the machine, or the world (world_iter, to the iteration's bound); what the
 * events: route has left of the input is dropped as it ends. */
static uam_stop_reason run_iter(uam_fuzz *f)
{
    uam_stop_reason why;
    if (!f->w) {
        why = uam_machine_run(f->m, f->cfg.iter_insns);
    } else {
        const uint64_t until = f->begin_time > UAM_LINK_NEVER - f->iter_time ? UAM_LINK_NEVER
                             : f->begin_time + f->iter_time;
        why = world_iter(f, f->cfg.iter_insns, until);
    }
    events_drop(f);
    return why;
}

/* After a run: hit_cpu and ender are the hart that ended it, whichever way it did. The
 * harness's hooks named it already where the stop was theirs; a fault loop, a debug trap, a
 * refused access or another tool's stop runs none of them. Where no one hart ended the run, or
 * in a world m did not stop (what m's last run says may be an earlier iteration's), hit_cpu
 * stays and ender is NULL. */
static void name_ender(uam_fuzz *f)
{
    f->ender = NULL;
    if (f->w && uam_world_reason(f->w, f->ti) == UAM_STOP_NONE)
        return;
    uam_hart *h = uam_machine_ended_by(f->m);
    f->ender = h;
    if (h)
        f->hit_cpu = uam_machine_cpu(f->m, uam_hart_index(h));
}

uam_machine *uam_fuzz_machine(const uam_fuzz *f) { return f->m; }
const uam_world_snapshot *uam_fuzz_world_snapshot(const uam_fuzz *f) { return f->wsnap; }

uam_status uam_fuzz_boot(uam_fuzz *f, uam_fuzz_result *r)
{
    uam_machine *m = f->m;
    memset(r, 0, sizeof(*r));
    if (f->booted)
        return UAM_ERR_INVALID;
    clear_flags(f);
    f->boot_arrivals = 0;
    uint64_t ic0 = uam_machine_icount(m);
    /* Until a boundary hook names the hart that arrived: the first, which a snapshot
     * taken at begin stands at. */
    uam_hart *first = uam_fuzz_hart(f);
    f->hit_cpu = uam_hart_cpu(first);
    if (is_begin(f, uam_hart_pc(first))) {
        /* Already there (e.g. resumed from a snapshot taken at begin): an arrival whose
         * hook must not run again when the hart starts. */
        count_marker(f, f->hit_cpu, uam_hart_pc(first));
        if (f->boot_arrivals++ >= f->cfg.begin_skip) {
            f->at_begin = true;
            r->stop = UAM_STOP_HOOK;
            r->hart = first;
        } else {
            uam_hart_skip_hooks_here(first);
        }
    }
    if (!f->at_begin) {
        f->ph = PH_BOOT;
        r->stop = f->w ? world_iter(f, f->cfg.boot_insns, UAM_LINK_NEVER)
                       : uam_machine_run(m, f->cfg.boot_insns);
        f->ph = PH_IDLE;
        name_ender(f);
        r->hart = f->ender;
    }
    r->group = uam_fuzz_group(f, r->hart);
    r->pc = f->hit_cpu->pc;
    r->insns = uam_machine_icount(m) - ic0;
    if (f->w && f->at_begin && !f->aborted) {
        /* m stopped at begin (its hook's stop, which it takes back: m runs on from there in
         * every iteration); the machines behind it ran up to its time. */
        if (uam_world_caught_stop(f->w) >= 0
            || (uam_world_reason(f->w, f->ti) != UAM_STOP_NONE && !uam_world_resume(f->w, f->ti))) {
            uam_log(UAM_LOG_ERROR, "fuzz", "machine %s reached the begin pc 0x%llx inside a "
                    "catch-up of a remote window's reader: it stands short of that reader's "
                    "access, and no snapshot is sound there", uam_machine_name(m),
                    (unsigned long long)r->pc);
            return UAM_ERR_INVALID;
        }
    }
    if (f->w && f->peer >= 0 && !f->aborted) {
        uam_machine *pm = uam_world_machine(f->w, (unsigned)f->peer);
        uam_log(UAM_LOG_ERROR, "fuzz", "boot did not reach the begin pc 0x%llx: machine %s "
                "stopped first (%s, status %lld)", (unsigned long long)f->cfg.begin_pc,
                uam_machine_name(pm), uam_stop_reason_str(uam_world_reason(f->w, (unsigned)f->peer)),
                (long long)uam_machine_stop_status(pm));
        return UAM_ERR_INVALID;
    }
    if (!f->at_begin || f->aborted) {
        if (!f->aborted)
            uam_log(UAM_LOG_ERROR, "fuzz", "boot did not reach the begin pc 0x%llx%s%s: %s at pc "
                    "0x%llx (%u arrivals)", (unsigned long long)f->cfg.begin_pc,
                    f->n_begin_pcs > 1 ? " (or another begin)" : "",
                    f->cfg.begin_skip ? " often enough" : "", uam_stop_reason_str(r->stop),
                    (unsigned long long)r->pc, f->boot_arrivals);
        return UAM_ERR_INVALID;
    }
    /* The hooks have run for this arrival at begin: iterations start past them, in the
     * snapshot as well, so begin-only mode does not end an iteration at its first pc. */
    uam_hart_skip_hooks_here(uam_machine_hart(m, f->hit_cpu->index));
    uam_status st = f->boot_fn ? f->boot_fn(f->boot_ctx, f, m) : UAM_OK;
    if (st != UAM_OK)
        return st;
    uam_uninit_boot_done(f->uninit);   /* every page written so far is the boot's */
    st = f->w ? uam_world_snapshot_take(f->w, &f->wsnap) : uam_snapshot_take(m, &f->snap);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "fuzz", "cannot snapshot the %s at the begin pc%s%s",
                f->w ? "world" : "machine", f->w ? ": " : "", f->w ? uam_snapshot_error() : "");
        return st;
    }
    if (f->w)
        f->begin_time = uam_machine_world_time(m);
    for (unsigned i = 0; i < f->ncpus; i++) {
        const uam_cov_state *cs = uam_coverage_state(f->cov_inst, i);
        f->snap_last_pc[i] = (cs ? cs : &f->cov)->last_pc;
    }
    if (f->cfg.save_snapshot) {
        st = f->w ? uam_world_snapshot_save(f->wsnap, f->cfg.save_snapshot)
                  : uam_snapshot_save(f->snap, f->cfg.save_snapshot);   /* written whole, then renamed */
        if (st != UAM_OK)
            return st;
        uam_log(UAM_LOG_INFO, "fuzz", "begin snapshot saved to %s", f->cfg.save_snapshot);
    }
    f->booted = true;
    f->last = *r;
    return UAM_OK;
}

static void classify(uam_fuzz *f, uam_fuzz_result *r)
{
    const uam_machine *m = f->m;
    r->verdict = UAM_FUZZ_OK;
    r->detail = 0;
    if (f->peer >= 0) {
        /* another machine stopped first (world_iter): its verdict, naming it */
        uam_machine *pm = uam_world_machine(f->w, (unsigned)f->peer);
        r->verdict = UAM_FUZZ_CRASH_PEER;
        r->hart = NULL;   /* no hart of m, which may have stopped too, later */
        r->group = 0;
        r->peer = (unsigned)f->peer;
        r->peer_name = uam_machine_name(pm);
        r->peer_stop = uam_world_reason(f->w, r->peer);
        r->peer_status = uam_machine_stop_status(pm);
        const uam_hart *ph = uam_machine_ended_by(pm);
        r->peer_pc = uam_hart_pc(ph ? ph : uam_machine_default_hart(pm));
        const bool st = r->peer_stop == UAM_STOP_REQUEST || r->peer_stop == UAM_STOP_HALT;
        r->detail = UAM_FUZZ_PEER_DETAIL(r->peer, r->peer_stop,
                                         st ? (uint64_t)r->peer_status : r->peer_pc);
        return;
    }
    if (f->ended && r->stop == UAM_STOP_HOOK)
        return;
    /* A guard hit this iteration: a STOP guard ended it, a FAULT guard's fault may be
     * the crash below. */
    const uam_guard_hit *gh = uam_machine_guard_hits(m) != f->guard_hits0
                            ? uam_machine_guard_last_hit(m) : NULL;
    if (r->stop == UAM_STOP_GUARD && gh) {
        r->verdict = UAM_FUZZ_CRASH_GUARD;
        r->guard_valid = true;
        r->guard = *gh;
        r->detail = gh->pc;
        return;
    }
    if (f->exc_crash) {
        r->verdict = UAM_FUZZ_CRASH_FAULT;
        r->exc_valid = true;
        r->exc = f->exc;
        r->detail = f->exc.pc;
        if (gh && gh->action == UAM_GUARD_FAULT && gh->cpu == f->hit_cpu->index) {
            r->guard_valid = true;
            r->guard = *gh;
        }
        return;
    }
    if (f->oracle) {
        r->verdict = UAM_FUZZ_CRASH_ORACLE;
        r->detail = f->oracle_pc;
        return;
    }
    if (f->irq_crash) {
        r->verdict = UAM_FUZZ_CRASH_ORACLE;
        r->irq_valid = true;
        r->irq = f->irq;
        r->detail = f->irq.lines & f->cfg.crash_irq_lines;
        return;
    }
    if (f->reset) {
        r->verdict = UAM_FUZZ_CRASH_ORACLE;
        r->reset = true;
        return;
    }
    switch (r->stop) {
    case UAM_STOP_REQUEST:
    case UAM_STOP_HALT:
        /* The firmware stopped the machine (a test finisher, a halt): a clean end of
         * the iteration with status 0, an assertion otherwise. */
        if (uam_machine_stop_status(m) != 0) {
            r->verdict = UAM_FUZZ_CRASH_ORACLE;
            r->detail = (uint64_t)uam_machine_stop_status(m);
        }
        return;
    case UAM_STOP_INSN_LIMIT:
    case UAM_STOP_TIME_LIMIT:
        r->verdict = UAM_FUZZ_TIMEOUT;
        return;
    case UAM_STOP_DEADLOCK:
    case UAM_STOP_LIVELOCK:
        r->verdict = UAM_FUZZ_HANG;
        r->detail = (uint64_t)r->stop;
        return;
    case UAM_STOP_FAULT_LOOP:
        r->verdict = UAM_FUZZ_CRASH_FAULT;
        r->detail = r->pc;
        return;
    default:
        /* A debug trap (a breakpoint instruction), or a hook that is not ours. */
        r->verdict = UAM_FUZZ_CRASH_ORACLE;
        r->detail = r->pc;
        return;
    }
}

/* ---- uninitialised reads (uam/uninit.h) -------------------------------- */

typedef struct uninit_fp {
    uam_fuzz_verdict verdict;
    uint64_t         detail, insns, path, output;
} uninit_fp;

static uint64_t fp_mix(uint64_t h, uint64_t v)
{
    h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    return h ^ (h >> 31);
}

/* What the run did that the comparison looks at. The path is the buckets it set, in the
 * order it set them, with their counts. */
static uninit_fp fingerprint(const uam_fuzz *f, const uam_fuzz_result *r)
{
    uninit_fp fp = { r->verdict, r->detail, r->insns, 0, digest(f->m) };
    uint64_t h = UINT64_C(0x1337c0d3);
    if (!f->touched.overflow) {
        for (uint32_t i = 0; i < f->touched.n; i++)
            h = fp_mix(h, (uint64_t)f->touched.idx[i] << 8 | f->map[f->touched.idx[i]]);
    } else {
        for (size_t w = 0; w + 8 <= f->cfg.map_size; w += 8) {
            uint64_t v;
            memcpy(&v, f->map + w, 8);
            if (v)
                h = fp_mix(fp_mix(h, w), v);
        }
    }
    fp.path = h;
    return fp;
}

/* Does this iteration's map hold a bucket no earlier iteration set? (And remember them.) */
static bool note_buckets(uam_fuzz *f)
{
    bool fresh = false;
    if (!f->touched.overflow) {
        for (uint32_t i = 0; i < f->touched.n; i++) {
            const uint32_t b = f->touched.idx[i];
            if (!(f->seen[b >> 3] & (1u << (b & 7)))) {
                f->seen[b >> 3] |= (uint8_t)(1u << (b & 7));
                fresh = true;
            }
        }
        return fresh;
    }
    for (size_t b = 0; b < f->cfg.map_size; b++)
        if (f->map[b] && !(f->seen[b >> 3] & (1u << (b & 7)))) {
            f->seen[b >> 3] |= (uint8_t)(1u << (b & 7));
            fresh = true;
        }
    return fresh;
}

/* Has this detail been reported before? Records it. */
static bool detail_is_new(uam_fuzz *f, uint64_t detail)
{
    if (!detail)
        detail = 1;
    if (f->uninit_n * 2 >= f->uninit_cap) {
        const size_t cap = f->uninit_cap ? f->uninit_cap * 2 : 1024;
        if (cap > (1u << 16))
            return true;   /* too many to keep: report each */
        uint64_t *t = calloc(cap, sizeof(*t));
        if (!t)
            return true;
        for (size_t i = 0; i < f->uninit_cap; i++)
            if (f->uninit_seen[i]) {
                size_t k = (size_t)(f->uninit_seen[i] * UINT64_C(0x9e3779b97f4a7c15)) & (cap - 1);
                while (t[k])
                    k = (k + 1) & (cap - 1);
                t[k] = f->uninit_seen[i];
            }
        free(f->uninit_seen);
        f->uninit_seen = t;
        f->uninit_cap = cap;
    }
    size_t k = (size_t)(detail * UINT64_C(0x9e3779b97f4a7c15)) & (f->uninit_cap - 1);
    while (f->uninit_seen[k]) {
        if (f->uninit_seen[k] == detail)
            return false;
        k = (k + 1) & (f->uninit_cap - 1);
    }
    f->uninit_seen[k] = detail;
    f->uninit_n++;
    return true;
}

/*
 * Run the iteration that just ended again, from the same snapshot, with the pages nothing
 * wrote filled, and compare. `r` is the first run's result and gets .uninit; everything
 * else the first run left in the harness (the map, the bucket record, the hit lists) is
 * put back.
 */
static void uninit_check(uam_fuzz *f, const uint8_t *data, size_t len, uam_fuzz_result *r)
{
    uam_machine *m = f->m;
    const uninit_fp base = fingerprint(f, r);
    const bool fresh = note_buckets(f);
    if (f->uninit_policy != UAM_FUZZ_UNINIT_ALL && !fresh)
        return;
    if (f->aborted)
        return;

    memcpy(f->map_save, f->map, f->cfg.map_size);
    const uint32_t save_n = f->touched.n;
    const bool save_over = f->touched.overflow;
    if (!save_over)
        memcpy(f->touched_save, f->touched.idx, sizeof(uint32_t) * save_n);
    const bool save_hits_valid = f->hits_valid;

    uam_fuzz_result r2;
    memset(&r2, 0, sizeof(r2));
    bool ran = false;
    uam_uninit_disarm(f->uninit);
    if (restore_begin(f) == UAM_OK && uam_uninit_arm(f->uninit) == UAM_OK) {
        clear_map(f);
        uam_cov_reset_prev(&f->cov);
        f->cov.last_pc = f->snap_last_pc[0];
        for (unsigned i = 1; i < f->ncpus; i++) {
            uam_cov_state *cs = uam_coverage_state(f->cov_inst, i);
            if (cs) {
                uam_cov_reset_prev(cs);
                cs->last_pc = f->snap_last_pc[i];
            }
        }
        clear_flags(f);
        set_digest(m, true);
        if (f->deliver(f->deliver_ctx, m, data, len) == UAM_OK) {
            const uint64_t ic0 = uam_machine_icount(m);
            f->hit_cpu = uam_hart_cpu(uam_fuzz_hart(f));
            f->guard_hits0 = uam_machine_guard_hits(m);
            f->ph = PH_ITER;
            r2.stop = run_iter(f);
            f->ph = PH_IDLE;
            name_ender(f);
            r2.pc = f->hit_cpu->pc;
            r2.insns = uam_machine_icount(m) - ic0;
            ran = !f->aborted && r2.stop != UAM_STOP_ERROR;
            if (ran)
                classify(f, &r2);
        }
    }
    uninit_fp fp2 = { 0 };
    if (ran)
        fp2 = fingerprint(f, &r2);
    size_t n_touch = 0;
    uint64_t total = 0;
    const uam_uninit_touch *t = uam_uninit_touches(f->uninit, &n_touch, &total);
    if (t)
        memcpy(f->touch_keep, t, sizeof(uam_uninit_touch) * n_touch);
    uam_uninit_disarm(f->uninit);

    /* put back what the first run left */
    memcpy(f->map, f->map_save, f->cfg.map_size);
    f->touched.n = save_n;
    f->touched.overflow = save_over;
    if (!save_over)
        memcpy(f->touched.idx, f->touched_save, sizeof(uint32_t) * save_n);
    f->hits_valid = save_hits_valid;

    uam_fuzz_uninit_result *u = &r->uninit;
    memset(u, 0, sizeof(*u));
    u->checked = ran;
    if (!ran)
        return;
    f->stats.uninit_checked++;
    u->verdict = r2.verdict;
    u->insns = r2.insns;
    u->touch = f->touch_keep;
    u->n_touch = n_touch;
    u->touch_total = total;
    if (fp2.verdict != base.verdict)
        u->kinds |= UAM_FUZZ_UNINIT_VERDICT;
    if (fp2.detail != base.detail)
        u->kinds |= UAM_FUZZ_UNINIT_DETAIL;
    if (fp2.insns != base.insns)
        u->kinds |= UAM_FUZZ_UNINIT_INSNS;
    if (fp2.path != base.path)
        u->kinds |= UAM_FUZZ_UNINIT_PATH;
    if (fp2.output != base.output)
        u->kinds |= UAM_FUZZ_UNINIT_OUTPUT;
    if (!u->kinds)
        return;
    f->stats.uninit_diverged++;
    u->diverged = true;
    u->detail = n_touch ? t[0].pc : (uint64_t)u->kinds << 56 | (r2.pc & UINT64_C(0x00ffffffffffffff));
    u->novel = detail_is_new(f, u->detail);
}

uam_status uam_fuzz_run_one(uam_fuzz *f, const uint8_t *data, size_t len, uam_fuzz_result *r)
{
    uam_machine *m = f->m;
    memset(r, 0, sizeof(*r));
    if (!f->booted || f->aborted)
        return UAM_ERR_INVALID;
    if (!f->deliver) {
        uam_log(UAM_LOG_ERROR, "fuzz", "no input route selected");
        return UAM_ERR_INVALID;
    }
    uam_uninit_disarm(f->uninit);
    uam_status st = restore_begin(f);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "fuzz", "restoring the begin snapshot failed");
        return st;
    }
    if (f->uninit)
        set_digest(m, true);   /* what the devices are sent, from here on */
    clear_map(f);
    uam_cov_reset_prev(&f->cov);
    f->cov.last_pc = f->snap_last_pc[0];
    for (unsigned i = 1; i < f->ncpus; i++) {
        uam_cov_state *cs = uam_coverage_state(f->cov_inst, i);
        if (cs) {
            uam_cov_reset_prev(cs);
            cs->last_pc = f->snap_last_pc[i];
        }
    }
    clear_flags(f);
    const bool log_cmp = f->cmp_armed;
    f->cmp_armed = false;
    f->cmp_valid = false;
    if (log_cmp) {
        uam_cmp_reset(f->cmp);
        uam_cmp_set_logging(f->cmp, true);
        uam_cmp_attach(f->cmp_inst, true);
    }
    st = f->deliver(f->deliver_ctx, m, data, len);
    if (st == UAM_ERR_REJECTED) {
        /* The input's fault, not the harness's: nothing ran, the next input goes on (in a
         * world of several machines from a whole restore: the route may have changed m,
         * which did not run). */
        f->full_restore = f->w != NULL;
        r->verdict = UAM_FUZZ_REJECTED;
        r->pc = uam_hart_pc(uam_fuzz_hart(f));
        if (log_cmp) {
            uam_cmp_set_logging(f->cmp, false);
            uam_cmp_attach(f->cmp_inst, false);
            f->cmp_valid = true;   /* empty: nothing ran */
        }
        f->stats.iterations++;
        f->stats.by_verdict[r->verdict]++;
        f->last = *r;
        return UAM_OK;
    }
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "fuzz", "delivering an input of %zu bytes failed: %s", len,
                uam_status_str(st));
        return st;
    }
    uint64_t ic0 = uam_machine_icount(m);
    f->hit_cpu = uam_hart_cpu(uam_fuzz_hart(f));
    f->guard_hits0 = uam_machine_guard_hits(m);
    f->ph = PH_ITER;
    r->stop = run_iter(f);
    f->ph = PH_IDLE;
    if (log_cmp) {
        uam_cmp_set_logging(f->cmp, false);
        uam_cmp_attach(f->cmp_inst, false);
        f->cmp_valid = true;
    }
    name_ender(f);
    r->pc = f->hit_cpu->pc;   /* the processor that ended it (the harness's hart otherwise) */
    r->hart = f->ender;
    r->group = uam_fuzz_group(f, r->hart);
    r->insns = uam_machine_icount(m) - ic0;
    if (f->aborted)
        return UAM_ERR_INVALID;
    if (r->stop == UAM_STOP_ERROR) {
        /* ember itself failed (bad IR, a site it cannot instrument): not the input's
         * doing, and every later input would fail the same way. */
        uam_log(UAM_LOG_ERROR, "fuzz", "internal error at pc 0x%llx: stopping",
                (unsigned long long)r->pc);
        return UAM_ERR_INVALID;
    }
    classify(f, r);
    f->stats.iterations++;
    f->stats.by_verdict[r->verdict]++;
    if (f->uninit && r->verdict == UAM_FUZZ_OK)
        uninit_check(f, data, len, r);
    f->last = *r;
    return UAM_OK;
}

uam_status uam_fuzz_set_cmp(uam_fuzz *f, unsigned modes)
{
    if (modes & ~UAM_FUZZ_CMP_LOG)
        return UAM_ERR_INVALID;
    if (modes == f->cmp_modes)
        return UAM_OK;
    if (modes && !f->cmp && !(f->cmp = uam_cmp_state_create(0)))
        return UAM_ERR_NOMEM;
    f->cmp_armed = f->cmp_valid = false;
    uam_instrument_remove(f->cmp_inst);
    f->cmp_inst = NULL;
    f->cmp_modes = 0;
    if (!modes)
        return UAM_OK;
    if (!(f->cmp_inst = uam_cmp_create(f->m, "fuzz-cmp", NULL, f->cmp)))
        return UAM_ERR_NOMEM;
    if (f->n_groups > 1)
        uam_cmp_set_groups(f->cmp_inst, f->group);
    f->cmp_modes = modes;
    /* attached only during a logged iteration */
    uam_cmp_attach(f->cmp_inst, false);
    return UAM_OK;
}

unsigned uam_fuzz_cmp_modes(const uam_fuzz *f) { return f->cmp_modes; }

bool uam_fuzz_cmp_arm(uam_fuzz *f)
{
    if (!(f->cmp_modes & UAM_FUZZ_CMP_LOG))
        return false;
    f->cmp_armed = true;
    return true;
}

const uam_cmp_entry *uam_fuzz_cmp_log(const uam_fuzz *f, size_t *n, uint64_t *dropped)
{
    if (!f->cmp_valid) {
        if (n)
            *n = 0;
        if (dropped)
            *dropped = 0;
        return NULL;
    }
    return uam_cmp_log(f->cmp, n, dropped);
}

void uam_fuzz_get_info(const uam_fuzz *f, uam_fuzz_info *info)
{
    *info = (uam_fuzz_info){ .map_size = f->cfg.map_size, .scheme = f->scheme,
                             .arch = uam_hart_isa(uam_fuzz_hart(f))->name,
                             .isa = uam_hart_isa(uam_fuzz_hart(f))->name };
}

uam_hart *uam_fuzz_hart(const uam_fuzz *f)
{
    /* 16.9: no hart named, the machine's first stands for the harness */
    return f->cfg.hart ? f->cfg.hart : uam_machine_default_hart(f->m);
}

uam_status uam_fuzz_run(uam_fuzz *f, const uam_fuzz_frontend *fe, void *ctx)
{
    /* Boot first: it may take long (a whole firmware start-up), and a frontend's peer
     * should not wait on it between hello and the first input. */
    uam_fuzz_result r;
    uam_status st = uam_fuzz_boot(f, &r);
    uam_fuzz_info info;
    uam_fuzz_get_info(f, &info);
    uam_status hs = fe->hello ? fe->hello(ctx, &info) : UAM_OK;
    if (st == UAM_OK)
        st = hs;
    if (st == UAM_OK && f->obs_fn)
        f->obs_fn(f->obs_ctx, 0, UAM_FUZZ_KIND_INIT, UAM_FUZZ_OK, 0, f->map, f->cfg.map_size);
    if (st == UAM_OK)
        st = fe->report(ctx, 0, UAM_FUZZ_OK, 0, f->map, f->cfg.map_size, UAM_FUZZ_KIND_INIT);
    while (st == UAM_OK && !f->aborted) {
        uint8_t *data;
        size_t len;
        uint64_t id;
        int n = fe->next_input(ctx, &data, &len, &id);
        if (n == 0)
            break;
        if (n < 0) {
            st = UAM_ERR_INVALID;
            break;
        }
        st = uam_fuzz_run_one(f, data, len, &r);
        if (st != UAM_OK)
            break;
        if (f->obs_fn)
            f->obs_fn(f->obs_ctx, id, UAM_FUZZ_KIND_ITER, r.verdict, r.detail, f->map,
                      f->cfg.map_size);
        st = fe->report(ctx, id, r.verdict, r.detail, f->map, f->cfg.map_size, UAM_FUZZ_KIND_ITER);
    }
    if (fe->bye)
        fe->bye(ctx);
    return f->aborted ? UAM_OK : st;
}

/* Zero the map for the next iteration: only the buckets the last uam_fuzz_map_hits listed
 * when that list is complete (a sparse map), else all of it. */
static void clear_map(uam_fuzz *f)
{
    if (!f->touched.overflow) {
        for (size_t i = 0; i < f->touched.n; i++)
            f->map[f->touched.idx[i]] = 0;
    } else if (f->hits_valid) {
        for (size_t i = 0; i < f->n_hits; i++)
            f->map[f->hits[i]] = 0;
    } else {
        memset(f->map, 0, f->cfg.map_size);
    }
    f->hits_valid = false;
    f->touched.n = 0;
    f->touched.overflow = false;
}

static int u32_cmp(const void *x, const void *y)
{
    uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
    return a < b ? -1 : a > b;
}

const uint32_t *uam_fuzz_map_hits(uam_fuzz *f, size_t max, size_t *n)
{
    f->hits_valid = false;
    if (max > f->cfg.map_size)
        max = f->cfg.map_size;
    if (f->cap_hits < max) {
        uint32_t *nh = realloc(f->hits, sizeof(*nh) * (max ? max : 1));
        if (!nh)
            return NULL;
        f->hits = nh;
        f->cap_hits = max;
    }
    if (!f->touched.overflow) {
        /* What the coverage op recorded: every bucket set since the clear, once each. */
        if (f->touched.n > max)
            return NULL;
        memcpy(f->hits, f->touched.idx, sizeof(uint32_t) * f->touched.n);
        qsort(f->hits, f->touched.n, sizeof(uint32_t), u32_cmp);
        f->n_hits = f->touched.n;
        f->hits_valid = true;
        *n = f->n_hits;
        return f->hits;
    }
    size_t k = 0;
    const size_t size = f->cfg.map_size;   /* a power of two */
    for (size_t w = 0; w < size; w += 8) {
        const size_t span = size - w < 8 ? size - w : 8;
        if (span == 8) {
            uint64_t word;
            memcpy(&word, f->map + w, 8);
            if (!word)
                continue;               /* most of a map is zero: skip 8 buckets at once */
        }
        for (size_t b = 0; b < span; b++) {
            if (!f->map[w + b])
                continue;
            if (k == max)
                return NULL;           /* denser than the caller wants */
            f->hits[k++] = (uint32_t)(w + b);
        }
    }
    f->n_hits = k;
    f->hits_valid = true;
    *n = k;
    return f->hits;
}

const uint32_t *uam_fuzz_map_touched(const uam_fuzz *f, size_t *n)
{
    if (f->touched.overflow)
        return NULL;
    *n = f->touched.n;
    return f->touched.idx;
}

void uam_fuzz_set_uninit_policy(uam_fuzz *f, unsigned policy)
{
    f->uninit_policy = policy == UAM_FUZZ_UNINIT_ALL ? UAM_FUZZ_UNINIT_ALL : UAM_FUZZ_UNINIT_NEW;
}

void uam_fuzz_set_iter_insns(uam_fuzz *f, uint64_t insns)
{
    f->cfg.iter_insns = insns ? insns : UAM_FUZZ_DEFAULT_ITER_INSNS;
}

void uam_fuzz_set_fixup(uam_fuzz *f, uam_input_fixup_fn fn, void *ctx)
{
    f->fixup = fn;
    f->fixup_ctx = ctx;
}

size_t uam_fuzz_fixup(uam_fuzz *f, uint8_t *data, size_t len, size_t cap)
{
    if (!f->fixup)
        return len;
    size_t n = f->fixup(f->fixup_ctx, data, len, cap);
    return n > cap ? cap : n;
}

const uint8_t *uam_fuzz_map(const uam_fuzz *f, size_t *size)
{
    if (size)
        *size = f->cfg.map_size;
    return f->map;
}

const uam_fuzz_result *uam_fuzz_last_result(const uam_fuzz *f) { return &f->last; }
const uam_fuzz_stats  *uam_fuzz_get_stats(const uam_fuzz *f) { return &f->stats; }

void uam_fuzz_abort(uam_fuzz *f)
{
    f->aborted = 1;
    uam_machine_stop(f->m, 130);
    if (f->w)
        uam_world_stop(f->w, 130);   /* another machine's turn may be running */
}

bool uam_fuzz_aborted(const uam_fuzz *f) { return f->aborted; }
