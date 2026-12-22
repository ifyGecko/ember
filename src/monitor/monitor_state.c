/*
 * monitor_state.c - The monitor's commands on the machine as a whole: snapshots, reset,
 * devices, heaps, line ends and interrupt inputs, port ends, a processor's whole state.
 *
 * Snapshots (uam/snapshot.h) are kept in memory by name, and can be written to and read
 * from files. Restoring one (or resetting) also brings back a run that had ended under
 * --monitor-hold: the machine is stopped there, and "cont" goes on.
 */
#define _POSIX_C_SOURCE 200809L   /* open_memstream, strdup */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "uam/heap.h"
#include "uam/name.h"
#include "uam/port.h"
#include "uam/regs.h"
#include "uam/snapshot.h"
#include "uam/wire.h"
#include "uam/world.h"
#include "monitor_int.h"

#define MAX_SNAPS 32u

typedef struct mon_snap {
    char         *name;
    uam_snapshot *s;
} mon_snap;

struct mon_state {
    uam_monitor *mon;
    uam_machine *m;
    mon_snap     snap[MAX_SNAPS];
};

static mon_state *S(uam_monitor *mon) { return *mon_state_slot(mon); }

/* ---- snapshots ------------------------------------------------------------------- */

static mon_snap *find_snap(mon_state *st, const char *name)
{
    for (unsigned i = 0; i < MAX_SNAPS; i++)
        if (st->snap[i].name && !strcmp(st->snap[i].name, name))
            return &st->snap[i];
    return NULL;
}

/* Free a snapshot the machine is still running: if it was the machine's baseline,
 * the machine stops tracking writes against it. */
static void forget_snap(mon_state *st, uam_snapshot *s)
{
    if (s)
        uam_snapshot_forget(st->m, s);
    uam_snapshot_free(s);
}

static mon_snap *new_snap(uam_monitor_call *c, mon_state *st, const char *name)
{
    mon_snap *s = find_snap(st, name);
    if (s) {   /* the name is taken again */
        forget_snap(st, s->s);
        s->s = NULL;
        return s;
    }
    for (unsigned i = 0; i < MAX_SNAPS; i++)
        if (!st->snap[i].name) {
            if (!(st->snap[i].name = strdup(name))) {
                uam_monitor_fail(c, "snap: out of memory");
                return NULL;
            }
            return &st->snap[i];
        }
    uam_monitor_fail(c, "snap: at most %u snapshots (snap drop NAME)", MAX_SNAPS);
    return NULL;
}

static void drop_snap(mon_snap *s)
{
    uam_snapshot_free(s->s);
    free(s->name);
    *s = (mon_snap){ 0 };
}

static void snap_fields(uam_monitor_call *c, const char *name, const uam_snapshot *s)
{
    uam_snapshot_info in;
    uam_snapshot_get_info(s, &in);
    uam_monitor_field(c, "snapshot", "%s", name);
    uam_monitor_field(c, "pc", "0x%llx", (unsigned long long)in.pc);
    uam_monitor_field(c, "icount", "%llu", (unsigned long long)in.icount);
    uam_monitor_field(c, "time", "%llu", (unsigned long long)in.now);
}

/* What the last snapshot call refused, as it logged it. */
static const char *snap_why(void)
{
    const char *e = uam_snapshot_error();
    return *e ? e : "out of memory";
}

static bool good_name(uam_monitor_call *c, const char *name)
{
    if (!name || !*name || strlen(name) > 64 || strchr(name, '/')) {
        uam_monitor_fail(c, "snap: NAME is a word (no '/'), up to 64 characters");
        return false;
    }
    return true;
}

static void cmd_snap(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    const char *sub = uam_monitor_arg(c, 1), *name = uam_monitor_arg(c, 2),
               *file = uam_monitor_arg(c, 3);
    int argc = uam_monitor_argc(c);
    if (!sub || !strcmp(sub, "list")) {
        for (unsigned i = 0; i < MAX_SNAPS; i++)
            if (st->snap[i].name) {
                uam_snapshot_info in;
                uam_snapshot_get_info(st->snap[i].s, &in);
                uam_monitor_print(c, "%s pc=0x%llx icount=%llu time=%llu pages=%llu",
                                  st->snap[i].name, (unsigned long long)in.pc,
                                  (unsigned long long)in.icount, (unsigned long long)in.now,
                                  (unsigned long long)in.mem_pages);
            }
        return;
    }
    if (!strcmp(sub, "save") && (argc == 3 || argc == 4)) {
        if (!good_name(c, name))
            return;
        uam_snapshot *s;
        if (uam_snapshot_take(st->m, &s) != UAM_OK) {
            uam_monitor_fail(c, "snap: the machine cannot be captured: %s", snap_why());
            return;
        }
        if (file && uam_snapshot_save(s, file) != UAM_OK) {
            uam_snapshot_free(s);
            uam_monitor_fail(c, "snap: %s", snap_why());
            return;
        }
        mon_snap *slot = new_snap(c, st, name);
        if (!slot) {
            uam_snapshot_free(s);
            return;
        }
        slot->s = s;
        snap_fields(c, name, s);
        if (file)
            uam_monitor_field(c, "file", "%s", file);
        return;
    }
    if (!strcmp(sub, "load") && argc == 3) {
        mon_snap *slot = find_snap(st, name);
        uam_snapshot *from_file = NULL;
        struct stat sb;
        if (!slot) {
            if (stat(name, &sb) != 0) {
                uam_monitor_fail(c, "snap: no snapshot '%s', and no such file", name);
                return;
            }
            if (uam_snapshot_load(name, &from_file) != UAM_OK) {
                uam_monitor_fail(c, "snap: %s", snap_why());
                return;
            }
        }
        const uam_snapshot *s = slot ? slot->s : from_file;
        if (uam_snapshot_restore(st->m, s) != UAM_OK) {
            uam_monitor_fail(c, "snap: '%s' does not fit the machine: %s", name,
                             snap_why());
            uam_snapshot_free(from_file);
            return;
        }
        snap_fields(c, name, s);
        forget_snap(st, from_file);
        mon_revive(st->mon, "snap");
        return;
    }
    if (!strcmp(sub, "write") && argc == 4) {
        mon_snap *slot = find_snap(st, name);
        if (!slot) {
            uam_monitor_fail(c, "snap: no snapshot '%s'", name);
            return;
        }
        if (uam_snapshot_save(slot->s, file) != UAM_OK) {
            uam_monitor_fail(c, "snap: %s", snap_why());
            return;
        }
        uam_monitor_field(c, "file", "%s", file);
        return;
    }
    if (!strcmp(sub, "read") && argc == 4) {
        if (!good_name(c, name))
            return;
        uam_snapshot *s;
        if (uam_snapshot_load(file, &s) != UAM_OK) {
            uam_monitor_fail(c, "snap: %s", snap_why());
            return;
        }
        mon_snap *slot = new_snap(c, st, name);
        if (!slot) {
            uam_snapshot_free(s);
            return;
        }
        slot->s = s;
        snap_fields(c, name, s);
        return;
    }
    if (!strcmp(sub, "drop") && argc == 3) {
        mon_snap *slot = find_snap(st, name);
        if (!slot) {
            uam_monitor_fail(c, "snap: no snapshot '%s'", name);
            return;
        }
        uam_snapshot_forget(st->m, slot->s);
        drop_snap(slot);
        return;
    }
    uam_monitor_fail(c, "snap save NAME [FILE] | load NAME|FILE | list | write NAME FILE | "
                     "read NAME FILE | drop NAME");
}

/* ---- reset ------------------------------------------------------------------------- */

static uam_brick *find_brick(uam_monitor_call *c, uam_machine *m, const char *path);

/* m is a machine of a world of several: the names the monitor gives carry their machine. */
static bool of_several(const uam_machine *m)
{
    const uam_world *w = uam_machine_world(m);
    return w && uam_world_nmachines(w) > 1;
}

static void cmd_reset(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    uam_machine *m = st->m;
    uam_name_where w;   /* the hart whose pc the reply gives */
    if (!uam_monitor_where(c, UAM_SEL_HART | UAM_MONITOR_SEL_OWN, &w))
        return;
    const char *kind = uam_monitor_arg(c, 1);
    if (uam_monitor_argc(c) > 2) {
        uam_monitor_fail(c, "reset [system|cpu|[MACHINE/]DOMAIN] [hart=NAME]");
        return;
    }
    if (!mon_may_write(c, "reset"))
        return;
    uam_reset_kind k = UAM_RESET_SYSTEM;
    uam_brick *domain = NULL;
    if (kind && !strcmp(kind, "cpu")) {
        k = UAM_RESET_CPU;
    } else if (kind && strcmp(kind, "system")) {
        /* A reset domain, by name (bricks lists them). */
        if (!(domain = find_brick(c, m, kind)))
            return;
        if (!uam_brick_is_reset_domain(domain)) {
            uam_monitor_fail(c, "reset: %s is a %s, not a reset domain (reset [system|cpu|"
                             "[MACHINE/]DOMAIN])", kind, uam_brick_type_name(domain)
                             ? uam_brick_type_name(domain) : uam_kind_name(uam_brick_kind(domain)));
            return;
        }
        k = UAM_RESET_DOMAIN;
    }
    /* As a reset the guest asks for: the reset hooks first, then the reset. */
    uam_machine_perform_reset(m, k, domain);
    if (of_several(m))   /* on a world of several machines, MACHINE/HART */
        uam_monitor_field(c, "hart", "%s/%s", uam_machine_name(m),
                          uam_brick_name(uam_hart_brick(w.hart)));
    else
        uam_monitor_field(c, "hart", "%s", uam_brick_name(uam_hart_brick(w.hart)));
    uam_monitor_field(c, "pc", "0x%llx", (unsigned long long)uam_hart_pc(w.hart));
    mon_revive(st->mon, "reset");
}

/* ---- bricks ------------------------------------------------------------------------- */

/* What a command names, through the resolver (uam/name.h): [MACHINE/]BRICK[:END] of this
 * machine, or /NAME of the world. NULL, with the reason given to the client, if none. */
static bool resolve(uam_monitor_call *c, uam_machine *m, const char *path, unsigned want,
                    uam_name_ref *ref)
{
    char err[600];
    if (uam_name_resolve(NULL, m, path, want, ref, err, sizeof(err)) != UAM_OK) {
        uam_monitor_fail(c, "%s: %s", uam_monitor_arg(c, 0), err);
        return false;
    }
    if (ref->machine && ref->machine != m) {
        uam_monitor_fail(c, "%s: %s is a brick of machine %s; this monitor is machine %s's",
                         uam_monitor_arg(c, 0), path, uam_machine_name(ref->machine),
                         uam_machine_name(m));
        return false;
    }
    return true;
}

static uam_brick *find_brick(uam_monitor_call *c, uam_machine *m, const char *path)
{
    uam_name_ref ref;
    return resolve(c, m, path, UAM_NAME_BRICK, &ref) ? ref.brick : NULL;
}

/* A brick of the machine: kind, type, name; a device's regions in every space. */
static void put_brick(uam_monitor_call *c, uam_machine *m, uam_brick *b)
{
    const uam_device *d = uam_brick_device(b);
    if (uam_brick_is_reset_domain(b)) {
        /* What it is under, and what is put under it itself. */
        char members[512] = "";
        size_t n = 0;
        uam_brick *x;
        for (unsigned i = 0; n < sizeof(members) && (x = uam_reset_domain_member(b, i)); i++)
            n += (size_t)snprintf(members + n, sizeof(members) - n, "%s%s", i ? "," : "",
                                  uam_brick_name(x));
        const uam_brick *up = uam_reset_domain_of(b);
        uam_monitor_print(c, "%s %s %s under=%s members=%s%s", uam_kind_name(uam_brick_kind(b)),
                          uam_brick_type_name(b), uam_brick_name(b),
                          up ? uam_brick_name(up) : "machine", n ? members : "none",
                          b->type->describe ? " describe" : "");
        return;
    }
    if (!d) {
        uam_monitor_print(c, "%s %s %s%s", uam_kind_name(uam_brick_kind(b)),
                          uam_brick_type_name(b), uam_brick_name(b),
                          b->type->describe ? " describe" : "");
        return;
    }
    unsigned regions = 0;   /* in every space */
    for (unsigned k = 0; k < uam_machine_nspaces(m); k++) {
        uam_space *sp = uam_machine_space_at(m, k);
        for (unsigned i = 0; i < uam_space_nregions(sp); i++)
            regions += uam_region_info_of(uam_space_region_at(sp, i)).dev == d;
    }
    uam_monitor_print(c, "%s %s %s regions=%u%s%s%s", uam_kind_name(uam_brick_kind(b)),
                      uam_brick_type_name(b) ? uam_brick_type_name(b) : "?",
                      uam_brick_name(b), regions, uam_device_ops_of(d)->peek ? " peek" : "",
                      uam_device_ops_of(d)->regs ? " regs" : "",
                      b->type->describe ? " describe" : "");
}

/* An instrument: what it is placed on (a hart, a space, or the whole machine) and whether
 * it alters the guest. */
static void put_instrument(uam_monitor_call *c, const uam_instrument *i)
{
    const uam_brick *t = uam_instrument_target(i);
    uam_monitor_print(c, "instrument %s %s on=%s %s%s", uam_brick_type_name(&i->brick),
                      uam_brick_name(&i->brick), t ? uam_brick_name(t) : "machine",
                      uam_instrument_altering(i) ? "altering" : "observing",
                      i->brick.type->describe ? " describe" : "");
}

/* A backend of the world: a stream, whether it is live now; a store, its mode; and the
 * device that took it. */
static void put_backend(uam_monitor_call *c, uam_brick *b)
{
    const uam_backend *be = uam_brick_backend(b);
    char by[160];
    const uam_brick *t = uam_backend_taker(be);
    if (t && uam_brick_machine(t))
        snprintf(by, sizeof(by), "%s/%s", uam_machine_name(uam_brick_machine(t)),
                 uam_brick_name(t));
    else
        snprintf(by, sizeof(by), "%s", t ? uam_brick_name(t) : "none");
    if (uam_backend_is_store(be))
        uam_monitor_print(c, "backend %s /%s mode=%s by=%s", uam_brick_type_name(b),
                          uam_brick_name(b), uam_store_mode_name(uam_backend_store_mode(be)), by);
    else
        uam_monitor_print(c, "backend %s /%s live=%s by=%s", uam_brick_type_name(b),
                          uam_brick_name(b), uam_backend_live(be) ? "yes" : "no", by);
}

static void cmd_bricks(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    uam_machine *m = st->m;
    if (uam_monitor_argc(c) > 2) {
        uam_monitor_fail(c, "bricks [[MACHINE/]BRICK|/NAME]");
        return;
    }
    if (uam_monitor_argc(c) == 2) {   /* one brick's line */
        uam_brick *b = find_brick(c, m, uam_monitor_arg(c, 1));
        if (!b)
            return;
        if (uam_brick_backend(b))
            put_backend(c, b);
        else if (uam_brick_kind(b) == UAM_KIND_INSTRUMENT)
            put_instrument(c, (const uam_instrument *)(const void *)b);
        else
            put_brick(c, m, b);
        return;
    }
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b))
        put_brick(c, m, b);
    /* Then the instruments, in the order placed. */
    for (unsigned k = 0; k < uam_machine_ninstruments(m); k++)
        put_instrument(c, uam_machine_instrument_at(m, k));
    /* Then the world's backends, in the order opened. */
    uam_world *w = uam_machine_world(m);
    for (uam_brick *b = uam_world_next(w, NULL); b; b = uam_world_next(w, b))
        if (uam_brick_backend(b))
            put_backend(c, b);
}

/* A space's name: a space begins with its brick (brick.h). */
static const char *space_name(const uam_space *sp)
{
    return uam_brick_name((const uam_brick *)(const void *)sp);
}

typedef struct line_ctx { uam_monitor_call *c; } line_ctx;

static void put_line(void *ctx, const char *text)
{
    uam_monitor_print(((line_ctx *)ctx)->c, "%s", text);
}

static void cmd_dev(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    if (uam_monitor_argc(c) != 2) {
        uam_monitor_fail(c, "dev [MACHINE/]NAME (bricks lists them)");
        return;
    }
    uam_brick *b = find_brick(c, st->m, uam_monitor_arg(c, 1));
    if (!b)
        return;
    uam_device *d = uam_brick_device(b);
    if (!d) {
        uam_monitor_fail(c, "dev: '%s' is a %s, not a device", uam_monitor_arg(c, 1),
                         uam_kind_name(uam_brick_kind(b)));
        return;
    }
    uam_monitor_field(c, "type", "%s", d->brick.type->type ? d->brick.type->type : "?");
    /* Its regions in every space, naming the space where the machine has more than one. */
    const unsigned nsp = uam_machine_nspaces(st->m);
    uam_space *first_sp = NULL;
    uam_region *first = NULL;
    for (unsigned k = 0; k < nsp; k++) {
        uam_space *sp = uam_machine_space_at(st->m, k);
        for (unsigned i = 0; i < uam_space_nregions(sp); i++) {
            uam_region *rg = uam_space_region_at(sp, i);
            const uam_region_info r = uam_region_info_of(rg);
            if (r.dev != d)
                continue;
            if (!first) {
                first = rg;
                first_sp = sp;
            }
            uam_monitor_print(c, "region %s 0x%llx+0x%llx prio %d%s%s%s", r.name ? r.name : "?",
                              (unsigned long long)r.base, (unsigned long long)r.size, r.prio,
                              r.disabled ? " (disabled)" : "", nsp > 1 ? " in " : "",
                              nsp > 1 ? space_name(sp) : "");
        }
    }
    /* Its description, then its registers (a table device's default description is that
     * listing: shown once). */
    const bool regs = uam_device_ops_of(d)->regs != NULL;
    line_ctx lc = { c };
    if (d->brick.type->describe && d->brick.type->describe != uam_regs_describe)
        d->brick.type->describe(&d->brick, put_line, &lc);
    if (regs)
        uam_device_reg_lines(d, put_line, &lc);
    if (d->brick.type->describe || regs)
        return;
    if (!uam_device_ops_of(d)->peek) {
        uam_monitor_print(c, "(the device can neither describe itself nor be read without "
                          "side effects)");
        return;
    }
    /* No description: its registers as it shows them without side effects, in the first
     * region it has (the first 64 of them), read through the space as a tool's access. */
    if (first) {
        const uam_region_info r = uam_region_info_of(first);
        unsigned w = uam_device_ops_of(d)->impl_min ? uam_device_ops_of(d)->impl_min : 4;
        if (w > 8)
            w = 8;
        uint64_t n = r.size / w < 64 ? r.size / w : 64;
        for (uint64_t k = 0; k < n; k++) {
            uint64_t v;
            if (uam_space_region_peek(first_sp, first, k * w, w, &v) == UAM_OK)
                uam_monitor_print(c, "+0x%03llx 0x%0*llx", (unsigned long long)(k * w),
                                  (int)(2 * w), (unsigned long long)v);
            else
                uam_monitor_print(c, "+0x%03llx --", (unsigned long long)(k * w));
        }
    }
}

/* ---- heaps --------------------------------------------------------------------------- */

static void cmd_heap(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    uam_instrument *hs[16];   /* the machine's heaps, in the order placed */
    size_t n = 0;
    for (unsigned k = 0; k < uam_machine_ninstruments(st->m) && n < 16; k++) {
        uam_instrument *i = uam_machine_instrument_at(st->m, k);
        uint64_t base, size;
        if (uam_heap_get_arena(i, &base, &size))
            hs[n++] = i;
    }
    if (uam_monitor_argc(c) == 2) {
        char *end;
        const char *t = uam_monitor_arg(c, 1);
        uint64_t addr = strtoull(t, &end, 0);
        if (end == t || *end) {
            uam_monitor_fail(c, "heap [ADDR]");
            return;
        }
        for (size_t i = 0; i < n; i++) {
            uam_heap_info in;
            if (uam_heap_block(hs[i], addr, &in)) {
                uam_monitor_field(c, "heap", "%s", uam_brick_name(&hs[i]->brick));
                uam_monitor_field(c, "block", "0x%llx+0x%llx", (unsigned long long)in.addr,
                                  (unsigned long long)in.size);
                uam_monitor_field(c, "live", "%s", in.live ? "yes" : "no (freed, in quarantine)");
                uam_monitor_field(c, "allocated-at", "0x%llx", (unsigned long long)in.alloc_site);
                if (!in.live)
                    uam_monitor_field(c, "freed-at", "0x%llx", (unsigned long long)in.free_site);
                return;
            }
        }
        uam_monitor_fail(c, "heap: 0x%llx is in no block of %s", (unsigned long long)addr,
                         n ? "the machine's heaps" : "any heap (the board has none)");
        return;
    }
    if (!n)
        uam_monitor_print(c, "(the board has no guarded heap)");
    for (size_t i = 0; i < n; i++) {
        uam_heap_stats s;
        uint64_t base, size;
        uam_heap_get_stats(hs[i], &s);
        uam_heap_get_arena(hs[i], &base, &size);
        uam_monitor_print(c, "%s 0x%llx+0x%llx allocs=%llu frees=%llu failed=%llu live=%llu/%llu "
                          "peak=%llu quarantined=%llu/%llu hits=%llu", uam_brick_name(&hs[i]->brick),
                          (unsigned long long)base, (unsigned long long)size,
                          (unsigned long long)s.allocs, (unsigned long long)s.frees,
                          (unsigned long long)s.failed, (unsigned long long)s.live_blocks,
                          (unsigned long long)s.live_bytes, (unsigned long long)s.peak_bytes,
                          (unsigned long long)s.quarantined_blocks,
                          (unsigned long long)s.quarantined_bytes, (unsigned long long)s.hits);
    }
}

/* ---- line ends -------------------------------------------------------------------- */

/* An end's path, BRICK:LINE; on a world of several machines MACHINE/BRICK:LINE (a cross
 * wire's far end is of another machine). */
static const char *end_path(const uam_line *l, char *buf, size_t n)
{
    const uam_machine *m = uam_brick_machine(uam_line_brick(l));
    char path[160];
    if (!m || !of_several(m))
        return uam_line_path(l, buf, n);
    snprintf(buf, n, "%s/%s", uam_machine_name(m), uam_line_path(l, path, sizeof(path)));
    return buf;
}

/* One end: "PATH in|out LEVEL", then what it is wired to ("-> a, b" from an output, "<- a"
 * into an input), and "held" where the monitor holds the input high. */
static void put_end(uam_monitor_call *c, const uam_line *l)
{
    char path[200], peer[200];
    char text[1024];
    const bool out = uam_line_is_out(l);
    int n = snprintf(text, sizeof(text), "%s %s %d", end_path(l, path, sizeof(path)),
                     out ? "out" : "in", uam_line_level(l));
    for (unsigned i = 0, np = uam_line_npeers(l); i < np && n > 0 && (size_t)n < sizeof(text); i++)
        n += snprintf(text + n, sizeof(text) - (size_t)n, "%s%s", i ? ", " : out ? " -> " : " <- ",
                      end_path(uam_line_peer(l, i), peer, sizeof(peer)));
    if (uam_line_driven(l) && n > 0 && (size_t)n < sizeof(text))
        snprintf(text + n, sizeof(text) - (size_t)n, " (held by irq)");
    uam_monitor_print(c, "%s", text);
}

static void cmd_lines(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    if (uam_monitor_argc(c) > 2) {
        uam_monitor_fail(c, "lines [[MACHINE/]BRICK]");
        return;
    }
    uam_brick *only = NULL;
    if (uam_monitor_argc(c) == 2 && !(only = find_brick(c, st->m, uam_monitor_arg(c, 1))))
        return;
    for (uam_brick *b = only ? only : uam_machine_next(st->m, NULL); b;
         b = only ? NULL : uam_machine_next(st->m, b))
        for (unsigned i = 0; i < uam_brick_nlines(b); i++)
            put_end(c, uam_brick_line_at(b, i));
    if (only && !uam_brick_nlines(only))
        uam_monitor_print(c, "(%s has no line ends)", uam_monitor_arg(c, 1));
}

/* ---- port ends -------------------------------------------------------------------- */

/* One port end: "PATH need|offer TYPE", "required" on a need sealing cannot leave open,
 * then what it is joined to ("-> a" from a need, "<- a, b" into an offer), or "(open)". */
static void put_port(uam_monitor_call *c, const uam_port *p)
{
    char path[200], peer[200];
    char text[1024];
    const bool offer = uam_port_is_offer(p);
    int n = snprintf(text, sizeof(text), "%s %s %s%s", uam_port_path(p, path, sizeof(path)),
                     offer ? "offer" : "need", uam_port_type_of(p)->name,
                     uam_port_required(p) ? " required" : "");
    const unsigned np = uam_port_npeers(p);
    for (unsigned i = 0; i < np && n > 0 && (size_t)n < sizeof(text); i++)
        n += snprintf(text + n, sizeof(text) - (size_t)n, "%s%s", i ? ", " : offer ? " <- " : " -> ",
                      uam_port_path(uam_port_peer(p, i), peer, sizeof(peer)));
    if (!np && n > 0 && (size_t)n < sizeof(text))
        snprintf(text + n, sizeof(text) - (size_t)n, " (open)");
    uam_monitor_print(c, "%s", text);
}

static void cmd_ports(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    if (uam_monitor_argc(c) > 2) {
        uam_monitor_fail(c, "ports [[MACHINE/]BRICK]");
        return;
    }
    uam_brick *only = NULL;
    if (uam_monitor_argc(c) == 2 && !(only = find_brick(c, st->m, uam_monitor_arg(c, 1))))
        return;
    for (uam_brick *b = only ? only : uam_machine_next(st->m, NULL); b;
         b = only ? NULL : uam_machine_next(st->m, b))
        for (unsigned i = 0; i < uam_brick_nports(b); i++)
            put_port(c, uam_brick_port_at(b, i));
    if (only && !uam_brick_nports(only))
        uam_monitor_print(c, "(%s has no port ends)", uam_monitor_arg(c, 1));
}

/* The line end a command names: [MACHINE/]BRICK:LINE. NULL, the reason given, if none. */
static uam_line *find_end(uam_monitor_call *c, uam_machine *m, const char *path)
{
    uam_name_ref ref;
    return resolve(c, m, path, UAM_NAME_LINE, &ref) ? ref.line : NULL;
}

/* "irq PATH 0|1": the monitor's own driver on an input, ORed with the wires into it (1
 * holds it high, 0 hands it back to them). "irq": the inputs it holds. */
static void cmd_irq(uam_monitor_call *c, void *ctx)
{
    mon_state *st = S(ctx);
    if (uam_monitor_argc(c) == 1) {
        char path[200];
        for (uam_brick *b = uam_machine_next(st->m, NULL); b; b = uam_machine_next(st->m, b))
            for (unsigned i = 0; i < uam_brick_nlines(b); i++)
                if (uam_line_driven(uam_brick_line_at(b, i)))
                    uam_monitor_print(c, "%s", uam_line_path(uam_brick_line_at(b, i), path,
                                                             sizeof(path)));
        return;
    }
    const char *vt = uam_monitor_arg(c, 2);
    if (uam_monitor_argc(c) != 3 || (strcmp(vt, "0") && strcmp(vt, "1"))) {
        uam_monitor_fail(c, "irq [[MACHINE/]BRICK:LINE 0|1]");
        return;
    }
    if (!mon_may_write(c, "irq: a line held"))
        return;
    uam_line *l = find_end(c, st->m, uam_monitor_arg(c, 1));
    if (!l)
        return;
    if (uam_line_is_out(l)) {
        uam_monitor_fail(c, "irq: %s is an output (its brick drives it); drive the input it is "
                         "wired to", uam_monitor_arg(c, 1));
        return;
    }
    if (uam_line_drive(l, vt[0] == '1') != UAM_OK) {
        uam_monitor_fail(c, "irq: %s takes many wires, each a driver of its own; drive the input "
                         "of one of them", uam_monitor_arg(c, 1));
        return;
    }
    char path[200];
    uam_monitor_field(c, "line", "%s", uam_line_path(l, path, sizeof(path)));
    uam_monitor_field(c, "held", "%d", uam_line_driven(l));
    uam_monitor_field(c, "level", "%d", uam_line_level(l));
}

/* ---- a processor's whole state (the ISA's own dump, as -d prints it) ------------------- */

static void cmd_cpustate(uam_monitor_call *c, void *ctx)
{
    (void)ctx;
    uam_name_where w;
    if (!uam_monitor_where(c, UAM_SEL_HART | UAM_MONITOR_SEL_OWN, &w))
        return;
    if (uam_monitor_argc(c) != 1) {
        uam_monitor_fail(c, "cpustate [hart=NAME]");
        return;
    }
    uam_cpu *cpu = uam_hart_cpu(w.hart);
    if (!cpu->isa->dump_state) {
        uam_monitor_fail(c, "cpustate: this ISA has no dump of its state");
        return;
    }
    char *text = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&text, &len);
    if (!f) {
        uam_monitor_fail(c, "cpustate: %s", strerror(errno));
        return;
    }
    uam_cpu_fp_fold(cpu);
    cpu->isa->dump_state(cpu, f);
    fclose(f);
    for (char *p = text, *nl; p && *p; p = nl ? nl + 1 : NULL) {
        nl = strchr(p, '\n');
        if (nl)
            *nl = 0;
        uam_monitor_print(c, "%s", p);
    }
    free(text);
}

/* ---- setup --------------------------------------------------------------------------- */

uam_status mon_add_state_commands(uam_monitor *mon)
{
    mon_state *st = calloc(1, sizeof(*st));
    if (!st)
        return UAM_ERR_NOMEM;
    st->mon = mon;
    st->m = uam_monitor_machine(mon);
    *mon_state_slot(mon) = st;
    static const struct {
        const char *name, *usage, *help;
        uam_monitor_fn fn;
        unsigned    flags;
    } cmds[] = {
        { "snap", "save NAME [FILE] | load NAME|FILE | list | write NAME FILE | read NAME FILE | "
          "drop NAME", "snapshots: keep the machine as it is, and go back to it", cmd_snap,
          UAM_MONITOR_CHANGES },
        { "reset", "[system|cpu|[MACHINE/]DOMAIN] [hart=NAME]", "reset the machine (or the "
          "harts only, or what a reset domain holds), as the guest asking would; the reply "
          "gives a hart's pc", cmd_reset, UAM_MONITOR_CHANGES },
        { "bricks", "[[MACHINE/]BRICK|/NAME]", "the machine's bricks (or one): kind, type, name; "
          "a device's regions; then its instruments and their targets; then the world's "
          "backends", cmd_bricks, 0 },
        { "dev", "[MACHINE/]NAME", "one device: its regions, and what state it is in", cmd_dev, 0 },
        { "heap", "[ADDR]", "the board's guarded heaps; with ADDR, the block it lies in", cmd_heap, 0 },
        { "lines", "[[MACHINE/]BRICK]", "line ends (a brick's, or every one): level, and what "
          "each is wired to", cmd_lines, 0 },
        { "ports", "[[MACHINE/]BRICK]", "port ends (a brick's, or every one): type, need or "
          "offer, and what each is joined to", cmd_ports, 0 },
        { "irq", "[[MACHINE/]BRICK:LINE 0|1]", "hold an input high (1) on top of its wires, or "
          "hand it back to them (0); alone, the inputs held", cmd_irq, UAM_MONITOR_CHANGES },
        { "cpustate", "[hart=NAME]", "the hart's whole state, system registers too, as -d dumps it",
          cmd_cpustate, 0 },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        uam_status s = uam_monitor_add_command(mon, cmds[i].name, cmds[i].usage, cmds[i].help,
                                               UAM_MONITOR_STOPPED_ONLY | cmds[i].flags,
                                               cmds[i].fn, mon);
        if (s != UAM_OK)
            return s;
    }
    return UAM_OK;
}

void mon_state_free(uam_monitor *mon)
{
    mon_state *st = S(mon);
    if (!st)
        return;
    for (unsigned i = 0; i < MAX_SNAPS; i++)
        if (st->snap[i].name)
            drop_snap(&st->snap[i]);
    free(st);
    *mon_state_slot(mon) = NULL;
}
