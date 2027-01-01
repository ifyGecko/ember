/*
 * snapshot.c - Machine snapshots (uam/snapshot.h).
 *
 * A snapshot is two parts:
 *   - the component state: a state stream (uam/state.h) with one record per
 *     component - "cpu", "isa", "sched", "exec", "dev/<name>", "state/<name>";
 *     a multiprocessor machine adds "cpu/<n>", "isa/<n>" and "exec/<n>" for
 *     processor n >= 1 and "smp" (where the interleaving stands); a machine with clock
 *     nodes (and only such a machine) adds "clock/<name>" per node, in the order placed
 *     (its epoch, its ratio and gate as set, its parent; a cycle clock its hart's cycles),
 *     and each timer saved names the clock it is armed on (state.c); a machine whose
 *     harts count on cycle clocks has "timeline" (now, floor) in place of "sched", and
 *     with several harts "rounds" (where the rounds of time stand) in place of "smp";
 *     a bus-timed hart that holds an interrupt change, a hart on a cycle clock that
 *     holds a steal not yet taken, or a bus-timed hart whose last instruction's stalls or
 *     steals its boundary has not yet read (exec.h, uam_bus_hart) adds "bus/<hart>" after
 *     its "exec" record, and only then; last of all (after a digest sink's "backend/NAME"
 *     records), a machine with a region a run moved or enabled away from where sealing left
 *     it (uam_space_region_move, _enable) adds "places": each such region's space, name,
 *     place among the regions of that name, base and enable bit. It is decoded when the
 *     snapshot is taken or loaded, and a restore puts every region back first (to its place
 *     there, or where sealing left it), before memory and every record; the state digest holds
 *     it decoded (not its bytes: the media records before it are left out), so two states
 *     that differ only in where a region sits or whether it is enabled digest otherwise. A
 *     machine whose regions are where sealing left them saves, and digests, what it did
 *     before;
 *   - memory: a copy of each RAM/ROM/ROMD backing store, held in an anonymous
 *     mapping so that all-zero pages, which are never copied, cost nothing. The regions
 *     are those of every address space of the machine, in the order the spaces were
 *     placed and then of each space's map. A store mapped in more than one region
 *     (uam_space_map_shared) is copied once, with the first region over it; a later
 *     region over it records which region it shares.
 *
 * The snapshot also carries the machine's brick list, copied when it is taken, so that it
 * can be checked against a machine without the one it was taken of: the bricks as
 * sealing listed them (each brick's kind, type and name, in the order placed), then the
 * altering instruments placed when it was taken (uam/instrument.h; each one's type and
 * name, in the order placed). Restore refuses at the first sealed brick that differs, and
 * names the instrument where the machine lacks one the snapshot has, or has one it lacks.
 * Observing instruments are never in it. A hart's type is its ISA's name; a device whose
 * ops name no type is written with the empty string (shown as "?").
 *
 * A world's snapshot (uam_world_snapshot_take) is one machine's snapshot per machine, in
 * the order created, and the world's own state: a stream (uam/state.h) holding, in a world
 * of several machines, one record "turn/NAME" per machine in the order created (its turns:
 * stopped, waiting, the reason it stopped, the messages that reached it since it began to
 * wait), then, only when the world's hub holds messages for a time (an arbitrated bus, not
 * yet settled), the record "held": each message's bus, sender (its node's name and port)
 * and the message itself, by bus, time, sender and the sender's count (the hub's own order
 * follows how the turns fell; it settles by bus, time, key and sender alone); in a world of
 * one machine nothing. What is in flight between machines is the
 * receiving machine's: a link message in its node's record, a cross-wire change in its
 * record "state/cross-wires" (both armed timers of that machine, saved and armed again by
 * its own stream); a remote window holds nothing. A restore matches the parts to the
 * world's machines by name, not by the order created (world_match).
 *
 * File layout, format version 6, one format for every snapshot (all integers
 * little-endian; str = u16 length + bytes, no NUL inside):
 *     "UAMSNAP\0", u32 version (6), u32 flags (0)
 *     str board, u32 machine count, u64 world time (the least of the machines', in the
 *         world's unit)
 *     u64 world state length, world state stream (empty in a world of one machine)
 *     per machine, in the order created:
 *         str machine
 *         u32 brick count, then per brick, in the order placed: u8 kind (uam_kind), str
 *             type, str name
 *         u32 altering instrument count, then per instrument, in the order placed: str
 *             type, str name
 *         u64 pc, u64 icount, u64 now            (processor 0, virtual time)
 *         u64 state length, state stream
 *         u32 region count, then per region, in the order above:
 *             str name, str space, u64 base, u64 size, u8 kind, u8 rom_mode, u8 shares,
 *             then, if shares is 0: u64 page count, page count x (u64 page index, page
 *             bytes; the last page of a region may be short);
 *             if shares is 1: str space, str name of the earlier region whose store it
 *             maps (one that shares none, of its size and kind)
 *     u64 checksum of every byte before it, and nothing after it
 *
 * A machine's snapshot saved alone (uam_snapshot_save) is the file of a world of one
 * machine, byte for byte. Loading bounds every count and length by the bytes the file has
 * left before it allocates or reads, so a truncated or corrupt file is refused with one
 * line; a file of another version (an older ember's) is refused without being read further.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "uam/snapshot.h"
#include "uam/machine_core.h"
#include "uam/instrument.h"
#include "uam/chardev.h"
#include "uam/input.h"
#include "uam/netdev.h"
#include "uam/link_route.h"

#define SNAP_MAGIC   "UAMSNAP"   /* 8 bytes with the NUL */
#define SNAP_VERSION 6u

typedef struct snap_region {
    char     *name;
    char     *space;       /* the name of its address space */
    uint64_t  base, size;
    uint8_t   kind;
    bool      rom_mode;
    int32_t   shares;      /* the earlier region whose store it maps, or -1: its own */
    uint8_t  *data;        /* size bytes, anonymous mapping; absent pages read as zero
                            * (NULL when it shares) */
    uint64_t *present;     /* pages that were copied (non-zero when taken) */
    uint64_t  n_present;
} snap_region;

/* A region's place a snapshot holds (its record "places"): a region whose place or enable
 * bit a run changed away from where sealing left it (uam_space_region_move, _enable). */
typedef struct snap_place {
    char     *space, *name;
    uint32_t  nth;         /* among its space's regions of that name, in decode order */
    uint64_t  base;
    bool      enabled;
} snap_place;

typedef struct snap_brick {
    uint8_t kind;          /* uam_kind */
    char   *type, *name;
} snap_brick;

typedef struct dev_entry dev_entry;

struct uam_snapshot {
    uint64_t     id;       /* unique per process; names the machine's baseline */
    char        *board, *machine;
    uint32_t     n_bricks; /* the whole list: the sealed bricks, then n_instr instruments */
    uint32_t     n_instr;
    snap_brick  *bricks;   /* the machine's brick list, each part in the order placed */
    uint64_t     pc, icount, now;
    uint64_t     wtime;    /* its machine's world time when taken (a file's header) */
    uint8_t     *state;
    size_t       state_len;
    uint32_t     n_regions;
    snap_region *regions;
    uint32_t     n_places; /* its "places" record, decoded (none: every region as sealed) */
    snap_place  *places;
};

/* A machine's turns in a world's snapshot (its record "turn/NAME"). */
typedef struct snap_turn {
    bool     done, parked;
    uint32_t reason;
    uint64_t unseen;       /* messages that reached it since it began to wait */
} snap_turn;

/* A world's snapshot: each machine's, in the order created, and the world's own state. */
struct uam_world_snapshot {
    char          *board;
    uint32_t       n;
    uam_snapshot **m;
    uint64_t       time;     /* the world's time when taken: the least of the machines' */
    uint8_t       *state;    /* the world's state stream (the turns); NULL: empty */
    size_t         state_len;
    snap_turn     *turns;    /* the stream's records as read, one per machine (NULL: none, a
                              * world of one machine) */
    uint32_t       n_held;   /* the messages its record "held" holds (0: none, no record) */
};

static uint64_t next_snapshot_id;   /* atomic: machines may live in different threads */

static uint64_t new_snapshot_id(void)
{
    return __atomic_add_fetch(&next_snapshot_id, 1, __ATOMIC_RELAXED);
}

static const char *str_or_empty(const char *s) { return s ? s : ""; }

/* What the last refusal in this thread said (uam_snapshot_error). */
static _Thread_local char last_error[512];
/* The machine a world's snapshot is at (a refusal names it), or NULL. */
static _Thread_local const char *err_machine;

static void clear_error(void) { last_error[0] = 0; }

/* Refuse: log the reason and keep it for uam_snapshot_error. */
static void snap_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void snap_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int at = err_machine ? snprintf(last_error, sizeof(last_error), "machine %s: ", err_machine)
                         : 0;
    if (at < 0 || (size_t)at >= sizeof(last_error))
        at = 0;
    vsnprintf(last_error + at, sizeof(last_error) - (size_t)at, fmt, ap);
    va_end(ap);
    uam_log(UAM_LOG_ERROR, "snapshot", "%s", last_error);
}

const char *uam_snapshot_error(void) { return last_error; }

static uint64_t region_pages(uint64_t size) { return (size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT; }

static bool test_bit(const uint64_t *bm, uint64_t i) { return (bm[i >> 6] >> (i & 63)) & 1; }
static void set_bit(uint64_t *bm, uint64_t i) { bm[i >> 6] |= UINT64_C(1) << (i & 63); }

static bool has_backing(const uam_region *r)
{
    return r->kind == UAM_REGION_RAM || r->kind == UAM_REGION_ROM || r->kind == UAM_REGION_ROMD;
}

/* The machine's backed regions as a snapshot holds them: every space's, in the order the
 * spaces were placed, each in map order; for each, its space's bus and the index of the
 * earlier region over the same store (-1: none). */
typedef struct mem_region {
    uam_region *r;
    uam_bus    *bus;
    uam_space  *space;
    int32_t     shares;
} mem_region;

typedef struct mem_list {
    mem_region *e;
    uint32_t    n;
} mem_list;

static bool mem_list_build(uam_machine *m, mem_list *l)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < uam_machine_nspaces(m); i++) {
        const uam_bus *bus = uam_space_bus(uam_machine_space_at(m, i));
        for (uint32_t k = 0; k < bus->n_regions; k++)
            n += has_backing(bus->regions[k]);
    }
    l->n = 0;
    l->e = calloc(n ? n : 1, sizeof(*l->e));
    if (!l->e)
        return false;
    for (unsigned i = 0; i < uam_machine_nspaces(m); i++) {
        uam_space *sp = uam_machine_space_at(m, i);
        uam_bus *bus = uam_space_bus(sp);
        for (uint32_t k = 0; k < bus->n_regions; k++) {
            uam_region *r = bus->regions[k];
            if (!has_backing(r))
                continue;
            int32_t sh = -1;
            for (uint32_t j = 0; j < l->n && sh < 0; j++)
                if (l->e[j].r->store == r->store)
                    sh = (int32_t)j;
            l->e[l->n++] = (mem_region){ .r = r, .bus = bus, .space = sp, .shares = sh };
        }
    }
    return true;
}

/* The name of a space, as a snapshot's region records it. */
static const char *space_name(const uam_space *sp)
{
    return str_or_empty(sp->brick.name);
}

/* ---- region places --------------------------------------------------------- */

#define SNAP_MAX_PLACES 4096u
#define SNAP_MAX_HELD   (UINT32_C(1) << 20)   /* messages a world's record "held" may hold */

/* Where sealing left r (bus.h, uam_bus_seal_places): its base then; a region added after
 * sealing, where it is. */
static uint64_t sealed_base(const uam_machine *m, const uam_region *r)
{
    return r->seal_idx != UINT32_MAX ? m->seal_bases[r->seal_idx] : r->base;
}

/* A region marked moved, away from where sealing left it. */
static bool place_away(const uam_machine *m, const uam_region *r)
{
    return r->base != sealed_base(m, r) || r->disabled != r->seal_disabled;
}

/* How many regions of bus before r, in decode order, share its name. */
static uint32_t region_nth(const uam_bus *bus, const uam_region *r)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < bus->n_regions && bus->regions[i] != r; i++)
        n += !strcmp(str_or_empty(bus->regions[i]->name), str_or_empty(r->name));
    return n;
}

/* The space of m that a snapshot names `name`, or NULL. */
static uam_space *space_named(uam_machine *m, const char *name)
{
    for (unsigned k = 0; k < uam_machine_nspaces(m); k++)
        if (!strcmp(space_name(uam_machine_space_at(m, k)), name))
            return uam_machine_space_at(m, k);
    return NULL;
}

/* The region a place names in m, or NULL. */
static uam_region *place_region(uam_machine *m, const snap_place *p)
{
    uam_space *sp = space_named(m, p->space);
    if (!sp)
        return NULL;
    uam_bus *bus = uam_space_bus(sp);
    for (uint32_t i = 0, n = 0; i < bus->n_regions; i++)
        if (!strcmp(str_or_empty(bus->regions[i]->name), p->name) && n++ == p->nth)
            return bus->regions[i];
    return NULL;
}

/* "places": every region of m away from its sealed place, the spaces in the order placed and
 * each one's regions in decode order (u32 count; per region: bytes space, bytes name, u32
 * nth, u64 base, bool enabled). Only when there is one: a machine whose regions decode
 * where sealing left them saves what it saved before. Written last (after the media
 * records); the state digest holds it decoded (uam_snapshot_digest): a region's place may
 * follow from the state of the device or hart that set it, but a device that does not keep
 * it (or a tool that moved it) leaves only the record to tell two such states apart. */
static bool save_places(uam_machine *m, uam_state_writer *w)
{
    uint32_t n = 0;
    for (unsigned k = 0; k < m->nspaces; k++) {
        const uam_bus *bus = m->spaces[k]->bus;
        for (uint32_t i = 0; bus->n_moved && i < bus->n_regions; i++)
            n += bus->regions[i]->moved && place_away(m, bus->regions[i]);
    }
    if (!n)
        return false;
    uam_state_begin(w, "places");
    uam_state_put_u32(w, n);
    for (unsigned k = 0; k < uam_machine_nspaces(m); k++) {
        const uam_space *sp = uam_machine_space_at(m, k);
        const uam_bus *bus = uam_space_bus((uam_space *)sp);
        for (uint32_t i = 0; i < bus->n_regions; i++) {
            const uam_region *r = bus->regions[i];
            if (!r->moved || !place_away(m, r))
                continue;
            const char *sn = space_name(sp), *rn = str_or_empty(r->name);
            uam_state_put_bytes(w, sn, strlen(sn));
            uam_state_put_bytes(w, rn, strlen(rn));
            uam_state_put_u32(w, region_nth(bus, r));
            uam_state_put_u64(w, r->base);
            uam_state_put_bool(w, !r->disabled);
        }
    }
    uam_state_end(w);
    return true;
}

static char *dup_ref(uam_state_reader *rd)
{
    size_t n;
    const void *p = uam_state_get_ref(rd, &n);
    if (!p || n > UINT16_MAX)
        return NULL;
    char *t = malloc(n + 1);
    if (t) {
        memcpy(t, p, n);
        t[n] = 0;
        if (memchr(t, 0, n)) {
            free(t);
            t = NULL;
        }
    }
    return t;
}

/* s's "places" record into s->places (a snapshot taken or loaded). False, with why: a
 * corrupt record (or none could be held: out of memory). */
static bool places_decode(uam_snapshot *s, char *why, size_t nwhy)
{
    uam_state_reader *rd = uam_state_reader_new(s->state, s->state_len, NULL);
    if (!rd) {
        snprintf(why, nwhy, "out of memory");
        return false;
    }
    bool ok = true;
    const char *name;
    while (ok && (name = uam_state_next(rd))) {
        if (strcmp(name, "places")) {
            uam_state_skip(rd);
            continue;
        }
        const uint32_t n = uam_state_get_u32(rd);
        if (s->places || !uam_state_ok(rd) || !n || n > SNAP_MAX_PLACES) {
            snprintf(why, nwhy, "corrupt places record");
            ok = false;
            break;
        }
        s->places = calloc(n, sizeof(*s->places));
        if (!s->places) {
            snprintf(why, nwhy, "out of memory");
            ok = false;
            break;
        }
        for (uint32_t i = 0; i < n && ok; i++) {
            snap_place *p = &s->places[i];
            s->n_places = i + 1;
            p->space = dup_ref(rd);
            p->name = p->space ? dup_ref(rd) : NULL;
            p->nth = uam_state_get_u32(rd);
            p->base = uam_state_get_u64(rd);
            p->enabled = uam_state_get_bool(rd);
            if (!p->name || !uam_state_ok(rd)) {
                snprintf(why, nwhy, "corrupt places record");
                ok = false;
            }
        }
        if (ok && !uam_state_at_end(rd)) {
            snprintf(why, nwhy, "corrupt places record");
            ok = false;
        }
        uam_state_skip(rd);
    }
    if (ok && !uam_state_ok(rd)) {
        snprintf(why, nwhy, "corrupt state: %s", uam_state_error(rd));
        ok = false;
    }
    uam_state_reader_free(rd);
    return ok;
}

static bool page_is_zero(const uint8_t *p, size_t n)
{
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        if (w)
            return false;
    }
    for (; i < n; i++)
        if (p[i])
            return false;
    return true;
}

/* ---- snapshot objects ---------------------------------------------------- */

static void free_regions(snap_region *rs, uint32_t n)
{
    for (uint32_t i = 0; rs && i < n; i++) {
        free(rs[i].name);
        free(rs[i].space);
        if (rs[i].data)
            munmap(rs[i].data, rs[i].size);
        free(rs[i].present);
    }
    free(rs);
}

void uam_snapshot_free(uam_snapshot *s)
{
    if (!s)
        return;
    free(s->board);
    free(s->machine);
    for (uint32_t i = 0; s->bricks && i < s->n_bricks; i++) {
        free(s->bricks[i].type);
        free(s->bricks[i].name);
    }
    free(s->bricks);
    free(s->state);
    free_regions(s->regions, s->n_regions);
    for (uint32_t i = 0; s->places && i < s->n_places; i++) {
        free(s->places[i].space);
        free(s->places[i].name);
    }
    free(s->places);
    free(s);
}

/* A region of the snapshot: its own copy of the store, or (shares >= 0) none. */
static uam_status region_alloc(snap_region *sr, const char *name, const char *space,
                               uint64_t base, uint64_t size, int32_t shares)
{
    sr->name = strdup(name);
    sr->space = strdup(space);
    sr->base = base;
    sr->size = size;
    sr->shares = shares;
    if (shares >= 0)
        return sr->name && sr->space ? UAM_OK : UAM_ERR_NOMEM;
    sr->present = calloc((region_pages(size) + 63) / 64, sizeof(uint64_t));
    void *p = size ? mmap(NULL, size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)
                   : MAP_FAILED;
    sr->data = p == MAP_FAILED ? NULL : p;
    return sr->name && sr->space && sr->present && sr->data ? UAM_OK : UAM_ERR_NOMEM;
}

void uam_snapshot_get_info(const uam_snapshot *s, uam_snapshot_info *info)
{
    memset(info, 0, sizeof(*info));
    info->board = s->board;
    info->machine = s->machine;
    info->nbricks = s->n_bricks;
    info->ninstruments = s->n_instr;
    info->pc = s->pc;
    info->icount = s->icount;
    info->now = s->now;
    info->state_bytes = s->state_len;
    for (uint32_t i = 0; i < s->n_regions; i++) {
        if (s->regions[i].shares >= 0)
            continue;   /* counted with the region whose store it is */
        info->mem_bytes += s->regions[i].size;
        info->mem_pages += s->regions[i].n_present;
    }
}

bool uam_snapshot_brick_at(const uam_snapshot *s, uint32_t i, uam_snapshot_brick *b)
{
    if (i >= s->n_bricks)
        return false;
    b->kind = (uam_kind)s->bricks[i].kind;
    b->type = s->bricks[i].type;
    b->name = s->bricks[i].name;
    return true;
}

/* ---- the brick list -------------------------------------------------------- */

/* The machine's altering instruments now, in the order placed: how many, and each into
 * v (when not NULL). */
static uint32_t altering_list(const uam_machine *m, const uam_brick **v)
{
    uint32_t n = 0;
    for (uint32_t k = 0; k < m->n_instr; k++)
        if (uam_instrument_altering(m->instr[k].i)) {
            if (v)
                v[n] = &m->instr[k].i->brick;
            n++;
        }
    return n;
}

/* Copy the machine's sealed brick list, then its altering instruments, into s. */
static bool copy_list(const uam_machine *m, uam_snapshot *s)
{
    const uint32_t na = altering_list(m, NULL), n = m->nlist + na;
    s->bricks = calloc(n ? n : 1, sizeof(*s->bricks));
    const uam_brick **alt = calloc(na ? na : 1, sizeof(*alt));
    if (!s->bricks || !alt) {
        free(alt);
        return false;
    }
    altering_list(m, alt);
    s->n_bricks = n;
    s->n_instr = na;
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; i++) {
        const uam_brick *b = i < m->nlist ? m->list[i] : alt[i - m->nlist];
        s->bricks[i].kind = (uint8_t)b->type->kind;
        s->bricks[i].type = strdup(str_or_empty(b->type->type));
        s->bricks[i].name = strdup(b->name);
        ok = s->bricks[i].type && s->bricks[i].name;
    }
    free(alt);
    return ok;
}

/* A brick for a person: its type (or "?") and name, with its kind first if `kind`. */
static const char *brick_text(char *buf, size_t n, bool kind, uint8_t k, const char *type,
                              const char *name)
{
    snprintf(buf, n, "%s%s%s \"%s\"", kind ? uam_kind_name((uam_kind)k) : "", kind ? " " : "",
             *type ? type : "?", name);
    return buf;
}

/* Whether the snapshot's altering instruments are the machine's, one for one in the
 * order placed; refuses (logged), naming an instrument one side lacks, or the first one
 * out of order. */
static bool same_instruments(const uam_machine *m, const uam_snapshot *s)
{
    const uint32_t na = altering_list(m, NULL), base = s->n_bricks - s->n_instr;
    const uam_brick **alt = calloc(na ? na : 1, sizeof(*alt));
    if (!alt) {
        snap_err("out of memory");
        return false;
    }
    altering_list(m, alt);
    bool ok = true;
    char a[300];
    /* One the snapshot was taken with that the machine lacks. */
    for (uint32_t i = 0; i < s->n_instr && ok; i++) {
        const snap_brick *sb = &s->bricks[base + i];
        bool found = false;
        for (uint32_t k = 0; k < na && !found; k++)
            found = !strcmp(sb->name, alt[k]->name) && !strcmp(sb->type, str_or_empty(alt[k]->type->type));
        if (!found) {
            snap_err("the snapshot was taken with the altering instrument %s, which the machine "
                     "does not have", brick_text(a, sizeof(a), false, sb->kind, sb->type, sb->name));
            ok = false;
        }
    }
    /* One the machine has that the snapshot was taken without. */
    for (uint32_t k = 0; k < na && ok; k++) {
        bool found = false;
        for (uint32_t i = 0; i < s->n_instr && !found; i++)
            found = !strcmp(s->bricks[base + i].name, alt[k]->name)
                    && !strcmp(s->bricks[base + i].type, str_or_empty(alt[k]->type->type));
        if (!found) {
            snap_err("the machine has the altering instrument %s, which the snapshot was taken "
                     "without", brick_text(a, sizeof(a), false, UAM_KIND_INSTRUMENT,
                                           str_or_empty(alt[k]->type->type), alt[k]->name));
            ok = false;
        }
    }
    /* The same ones, in another order. */
    for (uint32_t k = 0; k < na && ok; k++) {
        const snap_brick *sb = &s->bricks[base + k];
        if (strcmp(sb->name, alt[k]->name)) {
            char b[300];
            snap_err("altering instrument %u is %s in the snapshot, %s in the machine", (unsigned)k,
                     brick_text(a, sizeof(a), false, sb->kind, sb->type, sb->name),
                     brick_text(b, sizeof(b), false, UAM_KIND_INSTRUMENT,
                                str_or_empty(alt[k]->type->type), alt[k]->name));
            ok = false;
        }
    }
    free(alt);
    return ok;
}

/* Whether the snapshot's sealed brick list is the machine's, brick for brick; refuses
 * (logged) at the first difference, or names the first brick one side lacks. */
static bool same_list(const uam_machine *m, const uam_snapshot *s)
{
    const uint32_t sn = s->n_bricks - s->n_instr;
    const uint32_t n = sn < m->nlist ? sn : m->nlist;
    char a[300], b[300];
    for (uint32_t i = 0; i < n; i++) {
        const snap_brick *sb = &s->bricks[i];
        const uam_brick *mb = m->list[i];
        const char *type = str_or_empty(mb->type->type);
        const bool kinds = sb->kind != (uint8_t)mb->type->kind;
        if (kinds || strcmp(sb->type, type) || strcmp(sb->name, mb->name)) {
            snap_err("brick %u is %s, the machine has %s", (unsigned)i,
                     brick_text(a, sizeof(a), kinds, sb->kind, sb->type, sb->name),
                     brick_text(b, sizeof(b), kinds, (uint8_t)mb->type->kind, type, mb->name));
            return false;
        }
    }
    if (sn > n) {
        const snap_brick *sb = &s->bricks[n];
        snap_err("the snapshot has %u bricks, the machine %u: the machine has no brick %u, %s",
                 (unsigned)sn, (unsigned)m->nlist, (unsigned)n,
                 brick_text(a, sizeof(a), true, sb->kind, sb->type, sb->name));
        return false;
    }
    if (m->nlist > n) {
        const uam_brick *mb = m->list[n];
        snap_err("the machine has %u bricks, the snapshot %u: the snapshot has no brick %u, %s",
                 (unsigned)m->nlist, (unsigned)sn, (unsigned)n,
                 brick_text(a, sizeof(a), true, (uint8_t)mb->type->kind,
                            str_or_empty(mb->type->type), mb->name));
        return false;
    }
    return true;
}

/* ---- component records --------------------------------------------------- */

static bool device_saved(const uam_device *d)
{
    return !(d->brick.type->flags & UAM_BRICK_STATELESS);
}

/* The machine's devices in the order placed: the first after `d` (NULL: the first). */
static uam_device *next_device(const uam_machine *m, const uam_device *d)
{
    for (uam_brick *b = d ? d->brick.next : m->bricks; b; b = b->next)
        if (b->type->kind == UAM_KIND_DEVICE)
            return uam_brick_device(b);
    return NULL;
}

/* The devices whose state is saved, in machine order, with their record
 * names: "dev/" + name (unique in the machine). */
#define KEY_MAX 300
struct dev_entry {
    uam_device *dev;
    char        key[KEY_MAX];
};

typedef struct dev_table {
    dev_entry *e;
    uint32_t   n;
    uint32_t   cursor;   /* records come in machine order: try here first */
} dev_table;

static bool dev_table_build(const uam_machine *m, dev_table *t)
{
    uint32_t n = 0;
    for (const uam_device *d = next_device(m, NULL); d; d = next_device(m, d))
        n += device_saved(d);
    t->e = calloc(n ? n : 1, sizeof(*t->e));
    t->n = 0;
    t->cursor = 0;
    if (!t->e)
        return false;
    for (uam_device *d = next_device(m, NULL); d; d = next_device(m, d)) {
        if (!device_saved(d))
            continue;
        dev_entry *e = &t->e[t->n++];
        e->dev = d;
        snprintf(e->key, sizeof(e->key), "dev/%s", d->brick.name);
    }
    return true;
}

static uam_device *dev_table_find(dev_table *t, const char *key)
{
    for (uint32_t k = 0; k < t->n; k++) {
        uint32_t i = (t->cursor + k) % t->n;
        if (!strcmp(t->e[i].key, key)) {
            t->cursor = i + 1;
            return t->e[i].dev;
        }
    }
    return NULL;
}

static void save_cpu(const uam_cpu *cpu, uam_state_writer *w)
{
    uam_state_put_u32(w, (uint32_t)cpu->regfile_size);
    uam_state_put_u64(w, cpu->pc);
    uam_state_put_bytes(w, cpu->regfile, cpu->regfile_size);
    uam_state_put_u64(w, cpu->icount);
    uam_state_put_bool(w, cpu->waiting);
    uam_state_put_u32(w, cpu->priv);
    uam_state_put_bool(w, cpu->resv.valid);
    uam_state_put_u64(w, cpu->resv.addr);
    uam_state_put_u32(w, cpu->resv.size);
}

static void restore_cpu(uam_cpu *cpu, uam_state_reader *r)
{
    uam_state_expect_u32(r, (uint32_t)cpu->regfile_size, "register file size");
    cpu->pc = uam_state_get_u64(r);
    uam_state_get_bytes(r, cpu->regfile, cpu->regfile_size);
    cpu->icount = uam_state_get_u64(r);
    cpu->waiting = uam_state_get_bool(r);
    cpu->priv = uam_state_get_u32(r);
    cpu->resv.valid = uam_state_get_bool(r);
    cpu->resv.addr = uam_state_get_u64(r);
    cpu->resv.size = uam_state_get_u32(r);
    cpu->restores++;
}

/*
 * A hart's "exec" record: its translator's state between blocks. The first hart's record
 * also holds the run state's reset request and stall count; the other harts' records hold
 * zeros in those places.
 */
static void save_exec(const uam_machine *m, uint32_t i, uam_state_writer *w)
{
    const uam_exec *x = m->harts[i]->exec;
    const uam_run *run = &m->run;
    uam_state_put_bool(w, i == 0 && run->reset_request);
    uam_state_put_u32(w, i == 0 ? (uint32_t)run->reset_kind : 0);
    /* The note that the hooks at (pc, icount) already ran matters only while the hart stands
     * there (run_loop.inc step 4); once it has moved on, the note is saved as none, so a run
     * stopped at a pc hook and continued holds what the uncut run holds. */
    const uam_cpu *cpu = m->harts[i]->cpu;
    const bool here = x->hook_fired && x->hook_fired_pc == cpu->pc
                   && x->hook_fired_icount == cpu->icount;
    uam_state_put_bool(w, here);
    uam_state_put_u64(w, here ? x->hook_fired_pc : 0);
    uam_state_put_u64(w, here ? x->hook_fired_icount : 0);
    uam_state_put_bool(w, x->last_fetch_fault_valid);
    uam_state_put_u64(w, x->last_fetch_fault_pc);
    uam_state_put_u64(w, x->last_fetch_fault_icount);
    uam_state_put_u64(w, i == 0 ? run->stall : 0);
    uam_state_put_u64(w, i == 0 ? run->stall_icount : 0);
}

static void restore_exec(uam_machine *m, uint32_t i, uam_state_reader *r)
{
    uam_exec *x = m->harts[i]->exec;
    uam_run *run = &m->run;
    const bool reset_request = uam_state_get_bool(r);
    /* One compare, no chain of them: this is inlined into uam_snapshot_restore beside its
     * page loop, which a fuzz harness runs every input, and a branchier decode here costs
     * that loop registers. */
    const uint32_t kind = uam_state_get_u32(r);
    const uam_reset_kind reset_kind = kind <= UAM_RESET_DOMAIN ? (uam_reset_kind)kind
                                                               : UAM_RESET_SYSTEM;
    x->hook_fired = uam_state_get_bool(r);
    x->hook_fired_pc = uam_state_get_u64(r);
    x->hook_fired_icount = uam_state_get_u64(r);
    x->last_fetch_fault_valid = uam_state_get_bool(r);
    x->last_fetch_fault_pc = uam_state_get_u64(r);
    x->last_fetch_fault_icount = uam_state_get_u64(r);
    const uint64_t stall = uam_state_get_u64(r), stall_icount = uam_state_get_u64(r);
    if (i == 0) {
        run->reset_request = reset_request;
        run->reset_kind = reset_kind;
        run->stall = stall;
        run->stall_icount = stall_icount;
    }
}

/* A per-processor record name: "cpu" for processor 0, "cpu/<n>" for the others. */
static const char *cpu_key(char *buf, size_t n, const char *base, uint32_t i)
{
    if (i)
        snprintf(buf, n, "%s/%u", base, (unsigned)i);
    else
        snprintf(buf, n, "%s", base);
    return buf;
}

/* Write every component's record. Returns false (logged) if one cannot be saved. */
/* ---- streams: what a backend holds undelivered (uam/backend.h) ------------------------------ */

/* The world's brick b as a stream whose queue m's snapshots hold: a chardev, netdev or input
 * stream a brick of m took, whose queue is not kept elsewhere (UAM_BRICK_STATELESS). A video
 * or an audio stream or one of 3D calls holds nothing a snapshot keeps (video.h, audio.h,
 * gfx_sink.h). */
static uam_backend *machine_stream(const uam_machine *m, uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    if (!be || be->cls == UAM_BACKEND_BLOCKDEV || be->cls == UAM_BACKEND_VIDEO
        || be->cls == UAM_BACKEND_AUDIO || be->cls == UAM_BACKEND_GFX
        || (b->type->flags & UAM_BRICK_STATELESS)
        || !be->taker || be->taker->machine != m)
        return NULL;
    return be;
}

static const uam_backend_ops *stream_ops(const uam_backend *be)
{
    return (const uam_backend_ops *)(const void *)be->brick.type;
}

/* A video or audio stream a brick of m took whose chain is state (a digest sink: its frames
 * or chunks, an audio sink's sample frames, the running digest into c), or NULL. */
static uam_backend *media_stream(const uam_machine *m, uam_brick *b, uint64_t c[3])
{
    uam_backend *be = uam_brick_backend(b);
    if (!be || !be->taker || be->taker->machine != m
        || (be->cls != UAM_BACKEND_VIDEO && be->cls != UAM_BACKEND_AUDIO))
        return NULL;
    const uam_backend_ops *ops = (const uam_backend_ops *)(const void *)be->brick.type;
    return ops->chain && ops->set_chain && ops->chain(be, c) ? be : NULL;
}

static bool media_class(uint8_t cls)
{
    return cls == UAM_BACKEND_VIDEO || cls == UAM_BACKEND_AUDIO;
}

/* "backend/NAME" of a digest sink (video.h, audio.h): u8 the class, u64 its frames or
 * chunks, u64 an audio sink's sample frames (0 for video), u64 its running digest. Written
 * last, once the chain has begun; the host's record of what was presented, so the state
 * digest leaves it out (uam_snapshot_digest) and a restore into a run without that sink
 * passes it over. */
static void save_media(uam_machine *m, uam_state_writer *w)
{
    for (uam_brick *b = m->world->own; b; b = b->next) {
        uint64_t c[3];
        uam_backend *be = media_stream(m, b, c);
        if (!be || !c[0])
            continue;
        char key[300];
        snprintf(key, sizeof(key), "backend/%s", b->name);
        uam_state_begin(w, key);
        uam_state_put_u8(w, (uint8_t)be->cls);
        for (int i = 0; i < 3; i++)
            uam_state_put_u64(w, c[i]);
        uam_state_end(w);
    }
}

/* After a restore of m: each digest sink a brick of m took goes to the chain the snapshot
 * holds for it, or to none (nothing presented) where it holds none. */
static void media_restored(uam_machine *m, const uam_snapshot *s)
{
    for (uam_brick *b = m->world->own; b; b = b->next) {
        uint64_t c[3];
        uam_backend *be = media_stream(m, b, c);
        if (!be)
            continue;
        uint64_t want[3] = { 0, 0, 0 };
        uam_state_reader *rd = uam_state_reader_new(s->state, s->state_len, NULL);
        const char *n;
        while (rd && (n = uam_state_next(rd))) {
            if (!strncmp(n, "backend/", 8) && !strcmp(n + 8, b->name)) {
                const uint8_t cls = uam_state_get_u8(rd);
                uint64_t v[3];
                for (int i = 0; i < 3; i++)
                    v[i] = uam_state_get_u64(rd);
                if (uam_state_ok(rd) && cls == (uint8_t)be->cls)
                    memcpy(want, v, sizeof(want));
            }
            uam_state_skip(rd);
        }
        uam_state_reader_free(rd);
        ((const uam_backend_ops *)(const void *)be->brick.type)->set_chain(be, want);
    }
}

static bool stream_held(const uam_backend *be)
{
    if (be->cls == UAM_BACKEND_INPUT)
        return ((const uam_input *)(const void *)be)->held;
    return be->cls == UAM_BACKEND_CHARDEV && ((const uam_chardev *)(const void *)be)->held;
}

static bool stream_midway(const uam_backend *be)
{
    const uam_backend_ops *ops = stream_ops(be);
    return ops->midway && ops->save_place && ops->restore_place && ops->midway(be);
}

/* Whether the stream holds anything a snapshot keeps: queued input, or a source mid-way. A
 * held stream holds nothing of the machine's yet. */
static bool stream_pending(const uam_backend *be)
{
    if (stream_held(be))
        return false;
    if (be->cls == UAM_BACKEND_CHARDEV && ((const uam_chardev *)(const void *)be)->rx_len)
        return true;
    if (be->cls == UAM_BACKEND_NETDEV && ((const uam_netdev *)(const void *)be)->q_len)
        return true;
    if (be->cls == UAM_BACKEND_INPUT && ((const uam_input *)(const void *)be)->q_len)
        return true;
    return stream_midway(be);
}

/* "backend/NAME": the class, the queue (a chardev's bytes, a netdev's frames, an input
 * stream's events encoded as they enter, input.h), and whether a source's place follows,
 * then the place. */
static void save_stream(uam_backend *be, uam_state_writer *w)
{
    uam_state_put_u8(w, (uint8_t)be->cls);
    if (be->cls == UAM_BACKEND_CHARDEV) {
        const uam_chardev *cd = (const uam_chardev *)(const void *)be;
        uint8_t q[UAM_CHARDEV_RXBUF];
        for (size_t i = 0; i < cd->rx_len; i++)
            q[i] = cd->rx[(cd->rx_head + i) % UAM_CHARDEV_RXBUF];
        uam_state_put_u32(w, (uint32_t)cd->rx_len);
        uam_state_put_bytes(w, q, cd->rx_len);
    } else if (be->cls == UAM_BACKEND_INPUT) {
        const uam_input *in = (const uam_input *)(const void *)be;
        uam_state_put_u32(w, in->q_len);
        for (unsigned i = 0; i < in->q_len; i++) {
            uint8_t e[UAM_INPUT_EVENT_SIZE];
            uam_input_encode(&in->q[(in->q_head + i) % UAM_INPUT_QUEUE], 1, e);
            uam_state_put_bytes(w, e, sizeof(e));
        }
    } else {
        const uam_netdev *nd = (const uam_netdev *)(const void *)be;
        uam_state_put_u32(w, nd->q_len);
        for (unsigned i = 0; i < nd->q_len; i++) {
            const uam_netdev_frame *f = &nd->q[(nd->q_head + i) % UAM_NETDEV_QUEUE];
            uam_state_put_u16(w, f->len);
            uam_state_put_bytes(w, f->data, f->len);
        }
    }
    const bool place = stream_midway(be);
    uam_state_put_bool(w, place);
    if (place)
        stream_ops(be)->save_place(be, w);
}

static void netdev_drop_queue(uam_netdev *nd)
{
    while (nd->q_len) {
        free(nd->q[nd->q_head].data);
        nd->q_head = (nd->q_head + 1) % UAM_NETDEV_QUEUE;
        nd->q_len--;
    }
    nd->q_head = 0;
}

/* The stream the record "backend/NAME" names: false, with the refusal, when the world has
 * no stream of that name or one that keeps its queue elsewhere. */
static bool record_stream(const uam_machine *m, const char *name, uam_backend **out)
{
    *out = NULL;
    const char *bname = name + 8;
    uam_brick *b = NULL;
    for (uam_brick *o = m->world->own; o && !b; o = o->next)
        if (!strcmp(o->name, bname) && o->type->kind == UAM_KIND_BACKEND)
            b = o;
    uam_backend *be = uam_brick_backend(b);
    if (!be || be->cls == UAM_BACKEND_BLOCKDEV || be->cls == UAM_BACKEND_VIDEO
        || be->cls == UAM_BACKEND_AUDIO || be->cls == UAM_BACKEND_GFX) {
        snap_err("the snapshot holds input queued for the stream /%s, which this run %s", bname,
                 !be ? "does not have" : be->cls == UAM_BACKEND_VIDEO ? "has as a video stream"
                 : be->cls == UAM_BACKEND_AUDIO ? "has as an audio stream"
                 : be->cls == UAM_BACKEND_GFX ? "has as a stream of 3D calls" : "has as a store");
        return false;
    }
    if (b->type->flags & UAM_BRICK_STATELESS) {
        snap_err("the snapshot holds input queued for the stream /%s; this run's /%s (%s) keeps "
                 "its queue elsewhere", bname, bname, b->type->type);
        return false;
    }
    *out = be;
    return true;
}

/* Read the record of stream be into machine m: check it (apply false) or restore it (apply
 * true). False, with the refusal, when it is not be's: another class, a stream no device of
 * m took, or another source's place. */
static bool stream_record(const uam_machine *m, uam_backend *be, uint8_t cls,
                          uam_state_reader *r, bool apply)
{
    static const char *const cls_name[] = { "chardev", "netdev", "store", "video stream",
                                            "audio stream", "input stream",
                                            "stream of 3D calls" };
    const char *bname = be->brick.name;
    if (uam_state_ok(r) && cls != (uint8_t)be->cls) {
        snap_err("the snapshot holds input queued for the %s /%s; this run's /%s is a %s (%s)",
                 cls < UAM_ARRAY_LEN(cls_name) ? cls_name[cls] : "stream", bname, bname,
                 cls_name[be->cls],
                 be->brick.type->type);
        return false;
    }
    if (!be->taker || be->taker->machine != m) {
        snap_err("the snapshot holds input queued for the stream /%s, which no device of "
                 "machine %s takes in this run", bname, uam_machine_name((uam_machine *)m));
        return false;
    }
    uint32_t n = uam_state_get_u32(r);
    if (be->cls == UAM_BACKEND_CHARDEV) {
        uam_chardev *cd = (uam_chardev *)(void *)be;
        if (n > UAM_CHARDEV_RXBUF) {
            uam_state_fail(r, "%s: %u bytes queued do not fit", bname, n);
            return true;
        }
        uint8_t q[UAM_CHARDEV_RXBUF];
        uam_state_get_bytes(r, q, n);
        if (apply && uam_state_ok(r)) {
            /* Held, the stream keeps its own input after the snapshot's, unless the
             * snapshot puts its source back to a place (below), which that input is from. */
            size_t keep = cd->held ? cd->rx_len : 0;
            if (n + keep > UAM_CHARDEV_RXBUF) {
                uam_state_fail(r, "%s: %u bytes queued and %zu held do not fit", bname, n, keep);
                return true;
            }
            uint8_t held[UAM_CHARDEV_RXBUF];
            for (size_t i = 0; i < keep; i++)
                held[i] = cd->rx[(cd->rx_head + i) % UAM_CHARDEV_RXBUF];
            memcpy(cd->rx, q, n);
            memcpy(cd->rx + n, held, keep);
            cd->rx_head = 0;
            cd->rx_len = n + keep;
        }
    } else if (be->cls == UAM_BACKEND_INPUT) {
        uam_input *in = (uam_input *)(void *)be;
        if (n > UAM_INPUT_QUEUE) {
            uam_state_fail(r, "%s: %u events queued do not fit", bname, n);
            return true;
        }
        uam_input_event q[UAM_INPUT_QUEUE];
        for (uint32_t i = 0; i < n && uam_state_ok(r); i++) {
            uint8_t e[UAM_INPUT_EVENT_SIZE];
            uam_state_get_bytes(r, e, sizeof(e));
            if (uam_state_ok(r) && !uam_input_decode(e, sizeof(e), &q[i], 1)) {
                uam_state_fail(r, "%s: an event of no kind (%u)", bname, e[1]);
                return true;
            }
        }
        if (apply && uam_state_ok(r)) {
            /* Held, the stream keeps its own events after the snapshot's (as a chardev). */
            const unsigned keep = in->held ? in->q_len : 0;
            if (n + keep > UAM_INPUT_QUEUE) {
                uam_state_fail(r, "%s: %u events queued and %u held do not fit", bname, n,
                               keep);
                return true;
            }
            uam_input_event held[UAM_INPUT_QUEUE];
            for (unsigned i = 0; i < keep; i++)
                held[i] = in->q[(in->q_head + i) % UAM_INPUT_QUEUE];
            memcpy(in->q, q, n * sizeof(*q));
            memcpy(in->q + n, held, keep * sizeof(*held));
            in->q_head = 0;
            in->q_len = n + keep;
        }
    } else {
        uam_netdev *nd = (uam_netdev *)(void *)be;
        if (n > UAM_NETDEV_QUEUE) {
            uam_state_fail(r, "%s: %u frames queued do not fit", bname, n);
            return true;
        }
        if (apply)
            netdev_drop_queue(nd);
        for (uint32_t i = 0; i < n && uam_state_ok(r); i++) {
            uint16_t len = uam_state_get_u16(r);
            if (len > UAM_NETDEV_MTU) {
                uam_state_fail(r, "%s: a frame of %u bytes", bname, len);
                return true;
            }
            if (!apply) {
                uint8_t sink[UAM_NETDEV_MTU];
                uam_state_get_bytes(r, sink, len);
                continue;
            }
            uint8_t *d = malloc(len ? len : 1);
            if (!d) {
                uam_state_fail(r, "%s: out of memory", bname);
                return true;
            }
            uam_state_get_bytes(r, d, len);
            nd->q[nd->q_len++] = (uam_netdev_frame){ len, d };
        }
    }
    bool place = uam_state_get_bool(r);
    if (!place || !uam_state_ok(r))
        return true;
    const uam_backend_ops *ops = stream_ops(be);
    if (!ops->restore_place) {
        snap_err("the snapshot holds the place of the source of /%s, mid-way; this run's /%s "
                 "(%s) has no such source", bname, bname, be->brick.type->type);
        return false;
    }
    char why[160] = "";
    if (!ops->restore_place(be, r, apply, why, sizeof(why))) {
        snap_err("the snapshot holds the place of the source of /%s, mid-way; this run's /%s "
                 "(%s) is not that source: %s", bname, bname, be->brick.type->type, why);
        return false;
    }
    if (apply && be->cls == UAM_BACKEND_CHARDEV) {
        /* The source is back at the snapshot's place: what it queued from its start while
         * held is not input any more. */
        uam_chardev *cd = (uam_chardev *)(void *)be;
        cd->rx_len = n;
    }
    if (apply && be->cls == UAM_BACKEND_INPUT) {
        uam_input *in = (uam_input *)(void *)be;
        in->q_len = n;
        in->placed = true;   /* (streams_restored) */
    }
    return true;
}

/* Before a restore: the queue of every stream of m that is not held is emptied; the records
 * the snapshot holds fill them again. */
static void streams_empty(uam_machine *m)
{
    for (uam_brick *b = m->world->own; b; b = b->next) {
        uam_backend *be = machine_stream(m, b);
        if (be && be->cls == UAM_BACKEND_INPUT) {
            ((uam_input *)(void *)be)->placed = false;
            uam_input_forget_((uam_input *)(void *)be);   /* entered in the run that is undone */
        }
        if (!be || stream_held(be))
            continue;
        if (be->cls == UAM_BACKEND_CHARDEV) {
            uam_chardev *cd = (uam_chardev *)(void *)be;
            cd->rx_head = cd->rx_len = 0;
        } else if (be->cls == UAM_BACKEND_INPUT) {
            uam_input *in = (uam_input *)(void *)be;
            in->q_head = in->q_len = 0;
        } else {
            netdev_drop_queue((uam_netdev *)(void *)be);
        }
    }
}

/* After a restore of m: each input stream's source is told whether the snapshot put it at
 * a place (input.h, `restored`: a script re-arms its wait when it was left where it was). */
static void streams_restored(uam_machine *m)
{
    for (uam_brick *b = m->world->own; b; b = b->next) {
        uam_backend *be = machine_stream(m, b);
        if (!be || be->cls != UAM_BACKEND_INPUT)
            continue;
        uam_input *in = (uam_input *)(void *)be;
        if (in->ops->restored)
            in->ops->restored(in, in->placed);
    }
}

static bool save_components(uam_machine *m, uam_state_writer *w, dev_table *devs, bool *placed)
{
    for (uint32_t i = 0; i < m->nharts; i++) {
        const uam_isa *isa = m->harts[i]->cpu->isa;
        if (!isa->save || !isa->restore) {
            snap_err("ISA %s does not support snapshots", isa->name);
            return false;
        }
    }
    for (uam_device *d = next_device(m, NULL); d; d = next_device(m, d)) {
        if (device_saved(d) && (!d->brick.type->save || !d->brick.type->restore)) {
            snap_err("device %s (%s) has no save/restore; implement them "
                    "(uam/state.h) or mark it UAM_BRICK_STATELESS", str_or_empty(d->brick.name),
                    d->brick.type->type ? d->brick.type->type : "?");
            return false;
        }
    }

    if (m->world->rec)
        uam_record_saving_(m);
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_cpu *cpu = uam_machine_cpu(m, i);
        char key[32];
        uam_cpu_fp_fold(cpu);   /* the status register as the guest would read it (cpu.h) */
        uam_state_begin(w, cpu_key(key, sizeof(key), "cpu", i));
        save_cpu(cpu, w);
        uam_state_end(w);
        uam_state_begin(w, cpu_key(key, sizeof(key), "isa", i));
        cpu->isa->save(cpu, w);
        uam_state_end(w);
        uam_state_begin(w, cpu_key(key, sizeof(key), "exec", i));
        save_exec(m, i, w);
        uam_state_end(w);
        /* A bus-timed hart's interrupt change held or pending past its sample point, a
         * steal not yet taken, where the stalls and steals of an instruction whose poll is
         * not decided landed (exec.h, uam_bus_hart): "bus/HART", only when there is one. */
        if (uam_bus_saves(m->harts[i]->exec)) {
            char bkey[300];
            snprintf(bkey, sizeof(bkey), "bus/%s", m->harts[i]->brick.name);
            uam_state_begin(w, bkey);
            uam_bus_save(m->harts[i]->exec, w);
            uam_state_end(w);
        }
    }
    /* Virtual time, as the first hart's offset (the clock follows the processor
     * running, which a PC hook taking this snapshot mid-slice may not be). */
    if (m->cycle) {
        /* A machine whose harts count on cycle clocks: the timeline's now and floor (one
         * hart: the floor is now; several: the tick every hart has reached, the least of
         * their times; a hart's time is its cycle clock's record). */
        uint64_t floor = uam_sched_now(&m->sched);
        for (uint32_t i = 0; m->nharts > 1 && i < m->nharts; i++) {
            const uam_cpu *cpu = uam_machine_cpu(m, i);
            const uint64_t t = uam_clock_tick_of(cpu->clock, cpu->cycles);
            floor = i == 0 || t < floor ? t : floor;
        }
        uam_state_begin(w, "timeline");
        uam_state_put_u64(w, uam_sched_now(&m->sched));
        uam_state_put_u64(w, floor);
        uam_state_end(w);
    } else {
        uam_state_begin(w, "sched");
        uam_state_put_u64(w, uam_sched_now(&m->sched) - uam_machine_first_hart(m)->cpu->icount);
        uam_state_end(w);
    }
    if (m->nharts > 1 && m->cycle) {
        /* Where the rounds of time stand (run.c): the hart whose turn it is, the round's
         * end (0: not begun), whether a hart has retired an instruction in it, the settled
         * tick (fire_floor: where passive timers are re-armed from, clock.h; format 6).
         * Mid-turn (a pc hook), the running hart's turn goes on; what it ran so far counts.
         * The part of the round before a timer is not kept: it is the round's end or the
         * next timer, both restored. */
        const uam_run *x = &m->run;
        bool ran = x->round_ran;
        if (x->running)
            ran |= x->running->icount != x->slice_base;
        uam_state_begin(w, "rounds");
        uam_state_put_u32(w, x->slice_cpu);
        uam_state_put_u64(w, x->slice_left);
        uam_state_put_bool(w, ran);
        uam_state_put_u64(w, x->fire_floor);   /* the settled tick (clock.h), format 6 */
        uam_state_end(w);
    } else if (m->nharts > 1) {
        /* Where the interleaving stands. Mid-slice (a PC hook), the running
         * processor has used part of its slice since slice_left was set. */
        const uam_run *x = &m->run;
        uint32_t cpu = x->slice_cpu;
        uint64_t left = x->slice_left;
        bool ran = x->round_ran;
        if (x->running) {
            uint64_t used = x->running->icount - x->slice_base;
            left = used < left ? left - used : 0;
            ran |= used != 0;
            if (!left && ++cpu == m->nharts) {
                cpu = 0;
                ran = false;
            }
        }
        uam_state_begin(w, "smp");
        uam_state_put_u32(w, cpu);
        uam_state_put_u64(w, left);
        uam_state_put_bool(w, ran);
        uam_state_end(w);
    }
    /* Clock nodes: epoch, ratio and gate as set, parent (0 the root, a node its index). */
    for (uint32_t i = 0; i < m->clock_nodes.n; i++) {
        const uam_node_clock *c = m->clock_nodes.v[i];
        char key[300];
        snprintf(key, sizeof(key), "clock/%s", c->clock.brick.name);
        uam_state_begin(w, key);
        uam_state_put_u64(w, c->t0);
        uam_state_put_u64(w, c->c0);
        uam_state_put_u32(w, c->mul);
        uam_state_put_u32(w, c->div);
        uam_state_put_bool(w, c->open);
        uam_state_put_u16(w, uam_clock_is_node(c->parent) ? uam_node_of(c->parent)->index : 0);
        if (uam_clock_is_cycle(&c->clock))   /* its hart's time */
            uam_state_put_u64(w, *uam_cycle_of(&c->clock)->cycles);
        uam_state_end(w);
    }
    for (uint32_t i = 0; i < devs->n; i++) {
        uam_state_begin(w, devs->e[i].key);
        devs->e[i].dev->brick.type->save(&devs->e[i].dev->brick, w);
        uam_state_end(w);
    }
    for (uint32_t i = 0; i < m->n_state_parts; i++) {
        char key[300];
        snprintf(key, sizeof(key), "state/%s", m->state_parts[i].name);
        uam_state_begin(w, key);
        m->state_parts[i].save(m->state_parts[i].ctx, w);
        uam_state_end(w);
    }
    /* The world's streams a device of m took that hold input or a source mid-way, in the
     * order opened. */
    for (uam_brick *b = m->world->own; b; b = b->next) {
        uam_backend *be = machine_stream(m, b);
        if (!be || !stream_pending(be))
            continue;
        char key[300];
        snprintf(key, sizeof(key), "backend/%s", b->name);
        uam_state_begin(w, key);
        save_stream(be, w);
        uam_state_end(w);
    }
    /* The places of the streams a recorder or replayer takes (record.h): "replay/STREAM". */
    if (m->world->rec)
        uam_record_save_(m, w);
    /* Last, the chains of the digest sinks a brick of m took, then the regions' places away
     * from their sealed ones (both left out of the digest). */
    save_media(m, w);
    *placed = save_places(m, w);
    if (!uam_state_writer_ok(w)) {
        snap_err("out of memory saving the machine state");
        return false;
    }

    /* A timer armed by nobody's save would be lost by a restore. A host's timer is no guest
     * state (written as not armed whoever saves it): a recorder's or replayer's (record.h)
     * is saved by nobody. */
    for (const uam_timer *t = m->sched.head; t; t = t->next) {
        if (!t->host && !uam_state_writer_saved_timer(w, t)) {
            snap_err("an armed timer (deadline %llu) is not saved by its "
                    "owner; the device, ISA or extra state that arms it must save it with "
                    "uam_state_put_timer", (unsigned long long)t->when);
            return false;
        }
    }
    return true;
}

/* ---- take ----------------------------------------------------------------- */

void uam_snapshot_forget(uam_machine *m, const uam_snapshot *s)
{
    if (s && m->snap_devs && m->snap_devs_id == s->id) {
        free(m->snap_devs);
        m->snap_devs = NULL;
    }
    if (!m->snap_base || (s && s->id != m->snap_base))
        return;
    m->snap_base = 0;
    if (!m->uninit)   /* the uninit instrument keeps following writes */
        for (unsigned i = 0; i < uam_machine_nspaces(m); i++)
            uam_bus_dirty_stop(uam_space_bus(uam_machine_space_at(m, i)));
}

/* Make s the machine's baseline: memory now equals it, track writes from here. */
static void set_baseline(uam_machine *m, const uam_snapshot *s)
{
    /* Every space: bus->write_gen moves, so cached write access to the now-clean pages
     * goes before the next block runs. */
    for (unsigned i = 0; i < uam_machine_nspaces(m); i++)
        uam_bus_dirty_reset(uam_space_bus(uam_machine_space_at(m, i)));
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_machine_exec(m, i)->base_xgen = uam_machine_cpu(m, i)->xlate_gen;
        uam_machine_exec(m, i)->base_xpages = uam_machine_cpu(m, i)->xlate_pages;
    }
    m->snap_base = s->id;
}

/* Machine m's baseline is its part of a world snapshot now: nothing has reached it since
 * (uam_world_snapshot_restore_changed). */
static void world_baseline(uam_machine *m)
{
    m->snap_touched = false;
    m->snap_received = m->link_node ? uam_link_node_received(m->link_node) : 0;
}

uam_status uam_snapshot_take(uam_machine *m, uam_snapshot **out)
{
    *out = NULL;
    clear_error();
    if (!m->nharts) {
        snap_err("machine %s has no hart", uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    if (!uam_world_sealed(m->world)) {
        snap_err("machine %s is not sealed (uam_world_seal)", uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    if (m->remote_busy) {
        snap_err("machine %s is in the middle of an access through a remote window, whose "
                 "owner runs", uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    if (uam_run_in_call(&m->run)) {
        snap_err("machine %s is inside the handler of a call, whose instruction is not over: "
                 "take it before or behind the call (calls.h)", uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    uam_machine_take_in(m);   /* what its crossing queues hold is its own (crossing.c) */
    uam_snapshot *s = calloc(1, sizeof(*s));
    uam_state_writer *w = uam_state_writer_new(&m->sched);
    if (w)
        uam_state_writer_set_nodes(w, &m->clock_nodes);
    dev_table devs = { 0 };
    if (!s || !w || !dev_table_build(m, &devs)) {
        free(s);
        uam_state_writer_free(w);
        free(devs.e);
        return UAM_ERR_NOMEM;
    }
    /* Numbered before the components save, so that one can tell later that it is
     * restored to the state it saved (state.h). */
    const uint64_t id = new_snapshot_id();
    uam_state_writer_set_id(w, id);
    bool placed = false;
    bool saved = save_components(m, w, &devs, &placed);
    free(devs.e);
    if (!saved) {
        uam_state_writer_free(w);
        free(s);
        return UAM_ERR_INVALID;
    }
    size_t len;
    const uint8_t *data = uam_state_writer_data(w, &len);
    s->state = malloc(len ? len : 1);
    if (s->state)
        memcpy(s->state, data, len);
    s->state_len = len;
    uam_state_writer_free(w);
    char pwhy[120];
    if (s->state && placed && !places_decode(s, pwhy, sizeof(pwhy))) {
        uam_snapshot_free(s);
        snap_err("%s", pwhy);
        return UAM_ERR_NOMEM;
    }

    s->board = strdup(str_or_empty(m->board_name));
    s->machine = strdup(uam_machine_name(m));
    const uam_cpu *first = uam_machine_first_hart(m)->cpu;
    s->pc = first->pc;
    s->icount = first->icount;
    s->now = uam_sched_now(&m->sched);
    s->wtime = uam_machine_world_time(m);
    mem_list ml = { 0 };
    if (!mem_list_build(m, &ml)) {
        uam_snapshot_free(s);
        return UAM_ERR_NOMEM;
    }
    s->n_regions = ml.n;
    s->regions = calloc(s->n_regions ? s->n_regions : 1, sizeof(*s->regions));
    if (!s->state || !s->board || !s->machine || !s->regions || !copy_list(m, s)) {
        free(ml.e);
        uam_snapshot_free(s);
        return UAM_ERR_NOMEM;
    }

    for (uint32_t i = 0; i < s->n_regions; i++) {
        const uam_region *r = ml.e[i].r;
        snap_region *sr = &s->regions[i];
        if (region_alloc(sr, str_or_empty(r->name), space_name(ml.e[i].space), r->base, r->size,
                         ml.e[i].shares) != UAM_OK) {
            free(ml.e);
            uam_snapshot_free(s);
            return UAM_ERR_NOMEM;
        }
        sr->kind = (uint8_t)r->kind;
        sr->rom_mode = r->rom_mode;
        if (sr->shares >= 0)
            continue;   /* its store is the earlier region's copy */
        for (uint64_t p = 0, np = region_pages(r->size); p < np; p++) {
            uint64_t off = p << UAM_PAGE_SHIFT;
            size_t n = (size_t)(r->size - off < UAM_PAGE_SIZE ? r->size - off : UAM_PAGE_SIZE);
            if (page_is_zero(r->host + off, n))
                continue;
            memcpy(sr->data + off, r->host + off, n);
            set_bit(sr->present, p);
            sr->n_present++;
        }
    }
    free(ml.e);

    s->id = id;
    set_baseline(m, s);
    *out = s;
    return UAM_OK;
}

/* ---- restore -------------------------------------------------------------- */

typedef enum { REC_CPU, REC_ISA, REC_SCHED, REC_TIMELINE, REC_EXEC, REC_SMP, REC_CLOCK, REC_DEV, REC_PART,
               REC_STREAM, REC_UNKNOWN, REC_ROUNDS, REC_REPLAY, REC_BUS, REC_PLACES } rec_kind;

/* "base" (processor 0) or "base/<n>" for a processor this machine has: its number in *idx. */
static bool per_cpu(const uam_machine *m, const char *name, const char *base, uint32_t *idx)
{
    size_t n = strlen(base);
    if (strncmp(name, base, n))
        return false;
    if (!name[n]) {
        *idx = 0;
        return true;
    }
    if (name[n] != '/' || name[n + 1] < '1' || name[n + 1] > '9')
        return false;
    char *end;
    unsigned long v = strtoul(name + n + 1, &end, 10);
    if (*end || v >= m->nharts)
        return false;
    *idx = (uint32_t)v;
    return true;
}

/* What a record name refers to in machine m (a processor's number in *idx). */
static rec_kind classify(uam_machine *m, dev_table *devs, const char *name, uam_device **dev,
                         uam_state_part **part, uint32_t *idx)
{
    if (per_cpu(m, name, "cpu", idx))  return REC_CPU;
    if (per_cpu(m, name, "isa", idx))  return REC_ISA;
    if (per_cpu(m, name, "exec", idx)) return REC_EXEC;
    if (!strcmp(name, "sched") && !m->cycle) return REC_SCHED;
    if (!strcmp(name, "timeline") && m->cycle) return REC_TIMELINE;
    if (!strcmp(name, "smp") && m->nharts > 1 && !m->cycle) return REC_SMP;
    if (!strcmp(name, "rounds") && m->nharts > 1 && m->cycle) return REC_ROUNDS;
    if (!strncmp(name, "clock/", 6)) {
        for (uint32_t i = 0; i < m->clock_nodes.n; i++)
            if (!strcmp(m->clock_nodes.v[i]->clock.brick.name, name + 6)) {
                *idx = i;
                return REC_CLOCK;
            }
    }
    if (!strncmp(name, "dev/", 4) && (*dev = dev_table_find(devs, name)))
        return REC_DEV;
    if (!strncmp(name, "state/", 6)) {
        for (uint32_t i = 0; i < m->n_state_parts; i++) {
            if (!strcmp(m->state_parts[i].name, name + 6)) {
                *part = &m->state_parts[i];
                return REC_PART;
            }
        }
    }
    if (!strncmp(name, "bus/", 4)) {   /* a bus-timed hart's, or steals (uam_bus_hart, exec.h) */
        for (uint32_t i = 0; i < m->nharts; i++)
            if (m->cycle && !strcmp(m->harts[i]->brick.name, name + 4)) {
                *idx = i;
                return REC_BUS;
            }
    }
    if (!strncmp(name, "backend/", 8))
        return REC_STREAM;
    if (!strncmp(name, "replay/", 7))
        return REC_REPLAY;   /* a stream's place (record.h): the recorder's or replayer's */
    if (!strcmp(name, "places"))
        return REC_PLACES;   /* decoded when taken or loaded (s->places), put back first */
    return REC_UNKNOWN;
}

/* Whether snapshot s holds the record `name`. */
static bool holds_record(const uam_snapshot *s, const char *name)
{
    uam_state_reader *rd = uam_state_reader_new(s->state, s->state_len, NULL);
    bool found = false;
    const char *n;
    while (rd && !found && (n = uam_state_next(rd))) {
        found = !strcmp(n, name);
        uam_state_skip(rd);
    }
    uam_state_reader_free(rd);
    return found;
}

/* Everything that can be checked without changing the machine. */
static bool compatible(uam_machine *m, const uam_snapshot *s, dev_table *devs)
{
    if (strcmp(s->board, str_or_empty(m->board_name))) {
        snap_err("snapshot is of board '%s', the machine is '%s'", s->board,
                 str_or_empty(m->board_name));
        return false;
    }
    if (!uam_world_sealed(m->world)) {
        snap_err("machine %s is not sealed (uam_world_seal)", uam_machine_name(m));
        return false;
    }
    if (!same_list(m, s) || !same_instruments(m, s))
        return false;
    for (uint32_t i = 0; i < m->nharts; i++) {
        const uam_isa *isa = m->harts[i]->cpu->isa;
        if (!isa->restore) {
            snap_err("ISA %s does not support snapshots", isa->name);
            return false;
        }
    }
    mem_list ml;
    if (!mem_list_build(m, &ml)) {
        snap_err("out of memory");
        return false;
    }
    if (s->n_regions != ml.n) {
        snap_err("snapshot has %u memory regions, the machine %u",
                (unsigned)s->n_regions, (unsigned)ml.n);
        free(ml.e);
        return false;
    }
    for (uint32_t i = 0; i < s->n_regions; i++) {
        const uam_region *r = ml.e[i].r;
        const snap_region *sr = &s->regions[i];
        const char *sp = space_name(ml.e[i].space);
        /* A region a run moved is where the snapshot's place for it says, or (none) where
         * sealing left it: a restore puts it there (restore_places). */
        bool base_ok = sr->base == r->base;
        if (!base_ok) {
            const snap_place *pl = NULL;
            const uint32_t nth = region_nth(ml.e[i].bus, r);
            for (uint32_t k = 0; k < s->n_places && !pl; k++)
                if (!strcmp(s->places[k].space, sp) && !strcmp(s->places[k].name, sr->name)
                    && s->places[k].nth == nth)
                    pl = &s->places[k];
            base_ok = sr->base == (pl ? pl->base : sealed_base(m, r));
        }
        if (strcmp(sr->name, str_or_empty(r->name)) || strcmp(sr->space, sp)
            || !base_ok || sr->size != r->size || sr->kind != (uint8_t)r->kind) {
            snap_err("memory region %u differs: snapshot '%s/%s' at 0x%llx "
                    "(0x%llx bytes), machine '%s/%s' at 0x%llx (0x%llx bytes)", (unsigned)i,
                    sr->space, sr->name, (unsigned long long)sr->base,
                    (unsigned long long)sr->size, sp, str_or_empty(r->name),
                    (unsigned long long)r->base, (unsigned long long)r->size);
            free(ml.e);
            return false;
        }
        if (sr->shares != ml.e[i].shares) {
            const snap_region *a = sr->shares >= 0 ? &s->regions[sr->shares] : NULL;
            const mem_region *b = ml.e[i].shares >= 0 ? &ml.e[ml.e[i].shares] : NULL;
            snap_err("memory region %u (%s/%s) differs: in the snapshot it %s%s%s%s, in the "
                     "machine it %s%s%s%s", (unsigned)i, sp, str_or_empty(r->name),
                     a ? "shares the store of " : "has a store of its own", a ? a->space : "",
                     a ? "/" : "", a ? a->name : "",
                     b ? "shares the store of " : "has a store of its own",
                     b ? space_name(b->space) : "", b ? "/" : "",
                     b ? str_or_empty(b->r->name) : "");
            free(ml.e);
            return false;
        }
    }
    free(ml.e);
    for (uint32_t i = 0; i < s->n_places; i++) {
        const snap_place *p = &s->places[i];
        if (!place_region(m, p)) {
            snap_err("the snapshot holds the place of region %s/%s (%u), which this machine "
                     "does not have", p->space, p->name, (unsigned)p->nth);
            return false;
        }
    }

    /* Records and components must match one to one. */
    uam_state_reader *rd = uam_state_reader_new(s->state, s->state_len, NULL);
    if (!rd)
        return false;
    bool ok = true;
    unsigned n_core = 0, n_dev = 0, n_part = 0;
    const char *name;
    while (ok && (name = uam_state_next(rd))) {
        uam_device *d = NULL;
        uam_state_part *p = NULL;
        uint32_t idx;
        switch (classify(m, devs, name, &d, &p, &idx)) {
        case REC_CPU: case REC_ISA: case REC_SCHED: case REC_TIMELINE: case REC_EXEC: case REC_SMP: case REC_CLOCK:
        case REC_ROUNDS:
            n_core++;
            break;
        case REC_DEV:
            n_dev++;
            if (!d->brick.type->restore) {
                snap_err("device %s cannot restore its state", name + 4);
                ok = false;
            }
            break;
        case REC_PART: n_part++; break;
        case REC_REPLAY: case REC_BUS: case REC_PLACES: break;
        case REC_STREAM: {
            const uint8_t cls = uam_state_get_u8(rd);
            if (media_class(cls))   /* a digest sink's chain: media_restored */
                break;
            uam_backend *be;
            ok = record_stream(m, name, &be) && stream_record(m, be, cls, rd, false);
            break;
        }
        case REC_UNKNOWN:
            snap_err("snapshot holds state for '%s', which this machine "
                    "does not have", name);
            ok = false;
            break;
        }
        uam_state_skip(rd);
    }
    if (ok && !uam_state_ok(rd)) {
        snap_err("corrupt state: %s", uam_state_error(rd));
        ok = false;
    }
    uam_state_reader_free(rd);
    if (!ok)
        return false;

    unsigned want_dev = devs->n;
    /* cpu, isa and exec per processor, sched, smp with several, one per clock node */
    unsigned want_core = 3 * m->nharts + 1 + (m->nharts > 1 ? 1 : 0) + m->clock_nodes.n;
    if (n_core == want_core && n_dev == want_dev && n_part < m->n_state_parts) {
        for (uint32_t i = 0; i < m->n_state_parts; i++) {
            char rec[160];
            snprintf(rec, sizeof(rec), "state/%s", m->state_parts[i].name);
            if (!holds_record(s, rec)) {
                snap_err("the machine has state '%s', which the "
                        "snapshot does not hold", rec);
                return false;
            }
        }
    }
    if (n_core != want_core || n_dev != want_dev || n_part != m->n_state_parts) {
        snap_err("snapshot has %u core records, state for %u devices and "
                "%u extra parts; the machine needs %u, %u and %u (a different processor count?)",
                n_core, n_dev, n_part, want_core, want_dev, (unsigned)m->n_state_parts);
        return false;
    }
    return true;
}

/* A clock node's record (save_components): its settings and epoch as saved; its ratio is
 * derived again once every node's record is read. */
static void restore_clock(uam_machine *m, uam_node_clock *c, uam_state_reader *r)
{
    const uint64_t t0 = uam_state_get_u64(r), c0 = uam_state_get_u64(r);
    const uint32_t mul = uam_state_get_u32(r), div = uam_state_get_u32(r);
    const bool open = uam_state_get_bool(r);
    const uint16_t parent = uam_state_get_u16(r);
    if (!uam_state_ok(r))
        return;
    if (!mul || !div || parent > m->clock_nodes.n || parent == c->index) {
        uam_state_fail(r, "clock/%s: a ratio %u/%u, parent %u", c->clock.brick.name, (unsigned)mul,
                       (unsigned)div, (unsigned)parent);
        return;
    }
    c->t0 = t0;
    c->c0 = c0;
    c->mul = mul;
    c->div = div;
    c->open = open;
    c->parent = parent ? &m->clock_nodes.v[parent - 1]->clock : &m->clock;
    if (uam_clock_is_cycle(&c->clock)) {   /* its hart's time */
        const uint64_t cycles = uam_state_get_u64(r);
        if (uam_state_ok(r))
            *uam_cycle_of(&c->clock)->cycles = cycles;
    }
}

static bool restore_components(uam_machine *m, const uam_snapshot *s, dev_table *devs)
{
    uam_state_reader *r = uam_state_reader_new(s->state, s->state_len, &m->sched);
    if (!r) {
        snap_err("out of memory");
        return false;
    }
    uam_state_reader_set_nodes(r, &m->clock_nodes);
    uam_state_reader_set_id(r, s->id);
    uam_run *run = &m->run;
    uint64_t timeline = 0;   /* a cycle machine's now (its "timeline" record) */
    /* Owners re-arm their own timers; anything they do not re-arm stays idle. */
    uam_sched_cancel_all(&m->sched);
    streams_empty(m);
    for (uint32_t i = 0; i < m->nharts; i++)   /* a hart holds what its "bus/HART" says */
        uam_bus_clear(m->harts[i]->exec);
    /* ... and only that: a device's record that drives a hart's input itself (its outputs are
     * muted) stamps no change (a restore is no rise in time), so the record's state is put back
     * after every record */
    uam_bus_hart *bus_rec = calloc(m->nharts ? m->nharts : 1, sizeof *bus_rec);
    if (!bus_rec) {
        uam_state_reader_free(r);
        snap_err("out of memory");
        return false;
    }
    if (m->world->rec)
        uam_record_restore_begin_(m);
    const char *name;
    while ((name = uam_state_next(r))) {
        uam_device *d = NULL;
        uam_state_part *p = NULL;
        uint32_t i = 0;
        switch (classify(m, devs, name, &d, &p, &i)) {
        case REC_CPU:   restore_cpu(uam_machine_cpu(m, i), r); break;
        case REC_ISA:   uam_machine_cpu(m, i)->isa->restore(uam_machine_cpu(m, i), r); break;
        case REC_SCHED:
            /* saved as the offset from the first hart's count (restored before) */
            uam_run_set_now(&m->run, uam_machine_first_hart(m)->cpu->icount
                                     + uam_state_get_u64(r));
            break;
        case REC_TIMELINE: {
            timeline = uam_state_get_u64(r);
            const uint64_t floor = uam_state_get_u64(r);
            if (uam_state_ok(r) && (m->nharts > 1 ? floor > timeline : floor != timeline))
                uam_state_fail(r, "timeline: a floor (%llu) %s now (%llu)",
                               (unsigned long long)floor,
                               m->nharts > 1 ? "past" : "apart from", (unsigned long long)timeline);
            break;
        }
        case REC_EXEC:  restore_exec(m, i, r); break;
        case REC_ROUNDS:   /* as the instruction clock's slices: the hart, the round's end */
        case REC_SMP:
            run->slice_cpu = uam_state_get_u32(r);
            run->slice_left = uam_state_get_u64(r);
            run->round_ran = uam_state_get_bool(r);
            if (m->cycle)   /* rounds: the settled tick */
                run->fire_floor = uam_state_get_u64(r);
            /* (rounds: every hart may have had its turn, what is due not yet fired) */
            if (run->slice_cpu > m->nharts || (!m->cycle && run->slice_cpu == m->nharts))
                uam_state_fail(r, "%s: processor out of range", m->cycle ? "rounds" : "smp");
            break;
        case REC_CLOCK: restore_clock(m, m->clock_nodes.v[i], r); break;
        case REC_DEV:   d->brick.type->restore(&d->brick, r); break;
        case REC_PART:  p->restore(p->ctx, r); break;
        case REC_STREAM: {
            const uint8_t cls = uam_state_get_u8(r);
            if (media_class(cls)) {   /* a digest sink's chain: media_restored */
                for (int k = 0; k < 3; k++)
                    (void)uam_state_get_u64(r);
                break;
            }
            uam_backend *be;
            if (!record_stream(m, name, &be) || !stream_record(m, be, cls, r, true))
                uam_state_fail(r, "%s", uam_snapshot_error());
            break;
        }
        case REC_REPLAY: uam_record_place_(m, name + 7, r); break;
        case REC_BUS:
            uam_bus_restore(m->harts[i]->exec, r);
            bus_rec[i] = m->harts[i]->exec->bt;
            break;
        case REC_PLACES: uam_state_skip(r); continue;   /* put back first (restore_places) */
        case REC_UNKNOWN: uam_state_fail(r, "unexpected record"); break;
        }
        uam_state_leave(r, name);
    }
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_bus_hart *bt = &m->harts[i]->exec->bt;
        bt->stamped = bus_rec[i].stamped;
        bt->stamp = bus_rec[i].stamp;
        bt->held = bus_rec[i].held;
        bt->held_icount = bus_rec[i].held_icount;
        /* (a steal a device's record would arm again is the record's too) */
        bt->n_steal = bus_rec[i].n_steal;
        bt->steal_total = bus_rec[i].steal_total;
        memcpy(bt->steal, bus_rec[i].steal, sizeof bt->steal);
        bt->n_land = bus_rec[i].n_land;
        bt->land_stall = bus_rec[i].land_stall;
        bt->land_icount = bus_rec[i].land_icount;
        memcpy(bt->land, bus_rec[i].land, sizeof bt->land);
    }
    free(bus_rec);
    /* Every node's ratio follows from the settings restored, before a timer is armed on it. */
    uam_clock *bad;
    uam_clock_why why;
    if (uam_state_ok(r) && !uam_sched_derive_all(&m->clock_nodes, m->clock.hz, &bad, &why))
        uam_state_fail(r, "clock/%s: its settings do not fit (%s)", bad->brick.name,
                       why == UAM_CLOCK_FASTER ? "faster than the root"
                       : why == UAM_CLOCK_WIDE ? "beyond 64 bits" : "parents in a cycle");
    /* A cycle machine: the timeline at its now, and the hart running (a snapshot restored
     * from a pc hook) followed by it, with every epoch and its cycles restored. */
    if (uam_state_ok(r) && m->cycle) {
        uam_run_set_now(run, timeline);
        if (run->running)
            uam_cycle_catch_up(&m->sched, m->cycle);
    }
    bool ok = uam_state_ok(r);
    if (ok)
        uam_state_arm_timers(r);
    else
        snap_err("restore failed: %s", uam_state_error(r));
    uam_state_reader_free(r);
    return ok;
}

#define RESTORE_LINE 64   /* the bus tracks code in lines of this size */

/* Bring page p of region r to the snapshot's copy sr: when it differs, only the runs of
 * 64-byte lines that differ are stored, so that code sharing the page with the data an
 * iteration wrote keeps its translations. */
static void restore_page(uam_bus *bus, uam_region *r, const snap_region *sr, uint64_t p)
{
    uint64_t off = p << UAM_PAGE_SHIFT;
    size_t n = (size_t)(r->size - off < UAM_PAGE_SIZE ? r->size - off : UAM_PAGE_SIZE);
    if (!memcmp(r->host + off, sr->data + off, n))
        return;
    for (size_t l = 0; l < n;) {
        size_t ln = n - l < RESTORE_LINE ? n - l : RESTORE_LINE;
        if (!memcmp(r->host + off + l, sr->data + off + l, ln)) {
            l += ln;
            continue;
        }
        size_t end = l + ln;
        while (end < n) {
            size_t en = n - end < RESTORE_LINE ? n - end : RESTORE_LINE;
            if (!memcmp(r->host + off + end, sr->data + off + end, en))
                break;
            end += en;
        }
        uam_bus_region_store(bus, r, off + l, sr->data + off + l, end - l);
        l = end;
    }
}

/* Bring region r of bus to the snapshot's copy sr. Pages and lines that already match
 * are left alone (their translated code stays valid). Incremental: only the pages written
 * since the baseline, found a bitmap word at a time. The scan of the clean words runs every
 * fuzz iteration over the whole region, so it is kept to a loop of its own, apart from a
 * page's compare and store (in one loop with them it kept its index on the stack, and its
 * speed went with where the link placed it). A store marks its own page only, so the word
 * read once serves all its pages. */
/* The first word of bitmap dirty from w on (of nw) with a page set, else nw. */
static inline uint64_t next_dirty_word(const uint64_t *dirty, uint64_t w, uint64_t nw)
{
    while (w < nw && !dirty[w])
        w++;
    return w;
}

static void restore_region(uam_bus *bus, uam_region *r, const snap_region *sr, bool incremental)
{
    const uint64_t np = region_pages(r->size);
    if (!incremental) {
        for (uint64_t p = 0; p < np; p++)
            restore_page(bus, r, sr, p);
    } else {
        const uint64_t nw = (np + 63) >> 6;
        for (uint64_t w = 0; (w = next_dirty_word(r->dirty, w, nw)) < nw; w++) {
            for (uint64_t bits = r->dirty[w]; bits; bits &= bits - 1) {
                const uint64_t p = w << 6 | (uint64_t)__builtin_ctzll(bits);
                if (p < np)
                    restore_page(bus, r, sr, p);
            }
        }
    }
    if (r->kind == UAM_REGION_ROMD)
        uam_bus_romd_set_mode(bus, r, sr->rom_mode);
}

/* Bring backed memory to the snapshot's contents: the machine's backed regions in the
 * snapshot's order (mem_list_build's), which the compatibility check found to be its. */
static void restore_memory(uam_machine *m, const uam_snapshot *s)
{
    /* The dirty bits are to be trusted when every space tracked writes since the baseline
     * (a store is written through each space it is mapped in). */
    bool incremental = m->snap_base == s->id;
    for (unsigned k = 0; k < uam_machine_nspaces(m) && incremental; k++)
        incremental = uam_space_bus(uam_machine_space_at(m, k))->track_dirty;
    uint32_t i = 0;
    for (unsigned k = 0; k < uam_machine_nspaces(m); k++) {
        uam_bus *bus = uam_space_bus(uam_machine_space_at(m, k));
        for (uint32_t ri = 0; ri < bus->n_regions && i < s->n_regions; ri++) {
            uam_region *r = bus->regions[ri];
            if (!has_backing(r))
                continue;
            const snap_region *sr = &s->regions[i++];
            if (sr->shares < 0)   /* else restored with the region whose store it is */
                restore_region(bus, r, sr, incremental);
        }
    }
}

/* Whether s fits m, checked before anything of m changes; the device table for s is left
 * in m (restore_apply uses it). The device table and the compatibility check are the same
 * for every restore of one snapshot into one unchanged machine (a fuzz harness restores
 * one snapshot every iteration): done once, kept in the machine, then reused. */
static inline __attribute__((always_inline)) uam_status restore_prepare(uam_machine *m,
                                                                       const uam_snapshot *s)
{
    const bool cached = m->snap_devs && m->snap_devs_id == s->id;
    dev_table devs;
    if (cached) {
        devs = (dev_table){ .e = m->snap_devs, .n = m->snap_devs_n };
    } else {
        if (!dev_table_build(m, &devs))
            return UAM_ERR_NOMEM;
        free(m->snap_devs);
        m->snap_devs = NULL;
    }
    /* This machine's baseline is this snapshot: it was taken or restored here, so it
     * fits (the device list is the cached one). */
    if (!(cached && m->snap_base == s->id) ? !compatible(m, s, &devs)
                                           : m->instr_recheck && !same_instruments(m, s)) {
        if (!cached)
            free(devs.e);
        return UAM_ERR_INVALID;
    }
    m->instr_recheck = false;
    if (!cached) {
        m->snap_devs = devs.e;
        m->snap_devs_id = s->id;
        m->snap_devs_n = devs.n;
    }
    return UAM_OK;
}

/* Whether a region of m changed its place or enable bit since sealing (bus.h, n_moved):
 * one load and compare a space. */
static inline bool places_moved(const uam_machine *m)
{
    for (unsigned k = 0; k < m->nspaces; k++)
        if (m->spaces[k]->bus->n_moved)
            return true;
    return false;
}

/* Where r is to decode after restoring s (pr: the regions s's places name in m): its place
 * in s, or where sealing left it. */
static void place_target(const uam_machine *m, const uam_snapshot *s, uam_region *const *pr,
                         const uam_region *r, uint64_t *base, bool *on)
{
    for (uint32_t i = 0; i < s->n_places; i++)
        if (pr[i] == r) {
            *base = s->places[i].base;
            *on = s->places[i].enabled;
            return;
        }
    *base = sealed_base(m, r);
    *on = !r->seal_disabled;
}

/* One step of putting places back for every region that may be away: the regions s's
 * places name, then those m marked moved since sealing that s names none of. Step 0 turns off each
 * region that is to decode elsewhere or not at all, 1 moves them (off, so no overlap is met
 * on the way), 2 turns on those to decode; only step 2 can be refused (an overlap: a
 * snapshot not of this machine's map). */
static bool places_step(uam_machine *m, const uam_snapshot *s, uam_region *const *pr,
                        unsigned step)
{
    for (unsigned k = 0; k <= m->nspaces; k++) {
        uam_bus *bus = k ? m->spaces[k - 1]->bus : NULL;
        if (bus && !bus->n_moved)
            continue;
        const uint32_t n = bus ? bus->n_regions : s->n_places;
        for (uint32_t i = 0; i < n; i++) {
            uam_region *r = bus ? bus->regions[i] : pr[i];
            uam_bus *rb = bus;
            if (!bus) {
                rb = space_named(m, s->places[i].space)->bus;
            } else {
                if (!r->moved)
                    continue;
                bool named = false;
                for (uint32_t j = 0; j < s->n_places && !named; j++)
                    named = pr[j] == r;
                if (named)
                    continue;   /* put back with the places */
            }
            uint64_t base;
            bool on;
            place_target(m, s, pr, r, &base, &on);
            uam_status st = UAM_OK;
            if (step == 0 && !r->disabled && (!on || r->base != base))
                st = uam_bus_region_enable(rb, r, false);
            else if (step == 1 && r->base != base)
                st = uam_bus_region_move(rb, r, base);
            else if (step == 2 && on && r->disabled)
                st = uam_bus_region_enable(rb, r, true);
            if (st != UAM_OK) {
                snap_err("restore: region %s cannot decode %s 0x%llx, where the snapshot "
                         "has it", str_or_empty(r->name), step == 2 ? "at" : "moved to",
                         (unsigned long long)base);
                return false;
            }
        }
    }
    return true;
}

/* Every region at the place s holds for it, or where sealing left it (s names none): before
 * memory and every record, so a device or ISA restore op that derives a region's place
 * again from its own state finds it so, and one that does not leaves it right. */
__attribute__((noinline, cold)) static bool restore_places(uam_machine *m, const uam_snapshot *s)
{
    uam_region **pr = NULL;
    if (s->n_places) {
        if (!m->snap_places || m->snap_places_id != s->id || m->snap_places_n != s->n_places) {
            free(m->snap_places);
            m->snap_places = pr = calloc(s->n_places, sizeof(*pr));
            if (!pr) {
                snap_err("out of memory");
                return false;
            }
            m->snap_places_n = s->n_places;
            m->snap_places_id = 0;
            for (uint32_t i = 0; i < s->n_places; i++)
                if (!(pr[i] = place_region(m, &s->places[i]))) {
                    snap_err("the snapshot holds the place of region %s/%s, which this machine "
                             "does not have", s->places[i].space, s->places[i].name);
                    return false;
                }
            m->snap_places_id = s->id;
        }
        pr = m->snap_places;
    }
    for (unsigned step = 0; step < 3; step++)
        if (!places_step(m, s, pr, step))
            return false;
    return true;
}

/* Bring m to s, which restore_prepare found to fit. */
static inline __attribute__((always_inline)) uam_status restore_apply(uam_machine *m,
                                                                     const uam_snapshot *s)
{
    dev_table devs = { .e = m->snap_devs, .n = m->snap_devs_n };
    /* Memory first, so that device and extra-state restore callbacks see the
     * restored memory (to resync a flash file, re-read descriptors, ...). */
    const bool same_base = m->snap_base == s->id;
    /* Regions a run moved or enabled (none: one compare): back to their places first. */
    if (__builtin_expect(s->n_places != 0 || places_moved(m), 0) && !restore_places(m, s)) {
        m->snap_base = 0;
        return UAM_ERR_INVALID;
    }
    restore_memory(m, s);
    devs.cursor = 0;
    /* Levels restored are no changes: what a component does to its outputs while it is
     * restored reaches no sink, which restores its own view of the line (state.h). */
    if (!uam_machine_lines_mute(m)) {
        snap_err("out of memory");
        m->snap_base = 0;
        return UAM_ERR_NOMEM;
    }
    bool ok = restore_components(m, s, &devs);
    if (!ok) {
        uam_machine_lines_unmute(m);
        m->snap_base = 0;
        return UAM_ERR_INVALID;
    }
    /* What the platform derives from a hart's restored state, told again (isa.h). */
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_cpu *cpu = uam_machine_cpu(m, i);
        if (cpu->isa->restored)
            cpu->isa->restored(cpu);
    }
    uam_machine_lines_unmute(m);
    /* The wire bricks save nothing: their outputs follow the drivers just restored. What
     * a tool held is let go: the inputs' sinks hold what the snapshot saved. */
    if (m->n_driven)
        uam_machine_lines_release(m, false);
    uam_machine_wires_relevel(m);
    /* A stop requested after the snapshot (the firmware finishing, SIGINT)
     * belongs to the run that is being undone: the restored machine runs. */
    uam_run *run = &m->run;
    atomic_store_explicit(&run->stop_request, false, memory_order_relaxed);
    run->stop_status = 0;
    /* TLB contents and page tables may differ from what translations were made with: drop
     * them, and stop any block in flight at the next boundary. Not when they cannot
     * differ: this machine was at this snapshot before, the processor's translation state
     * has not moved since (every change bumps xlate_gen or xlate_pages) and nothing it
     * translated came from tables in guest memory (xlate_tables), which is going back to
     * other contents. Then translated code keeps its links and the data-TLB its entries
     * for loads, which a fuzz harness restoring before every input would otherwise
     * rebuild each time. */
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_cpu *cpu = uam_machine_cpu(m, i);
        /* what F ops raised since the snapshot belongs to the run that is undone: its
         * status register is the one just restored (cpu.h, uam_cpu_fp) */
        cpu->fp.acc = cpu->fp.last = cpu->fp.res = 0;
        if (same_base && !cpu->xlate_tables && cpu->xlate_gen == uam_machine_exec(m, i)->base_xgen
            && cpu->xlate_pages == uam_machine_exec(m, i)->base_xpages)
            uam_cpu_request_exit(cpu);
        else
            uam_cpu_xlate_changed(cpu);
    }
    set_baseline(m, s);
    streams_restored(m);
    media_restored(m, s);
    if (m->world->rec)
        uam_record_restored_(m);   /* the streams' places (record.h) */
    /* Passive timers (clock.h) are in no snapshot: each to its first tick at or past the
     * settled tick restored, its phase following from virtual time. */
    if (m->sched.passive)
        uam_sched_passive_rearm(&m->sched, uam_machine_settled(m));
    /* Restored from a PC hook in the middle of a slice: the scheduler resumes
     * from the restored slice state rather than the one in flight. */
    if (m->nharts > 1 && run->running)
        run->smp_resync = true;
    return UAM_OK;
}

uam_status uam_snapshot_restore(uam_machine *m, const uam_snapshot *s)
{
    clear_error();
    if (!m->nharts)
        return UAM_ERR_INVALID;
    if (m->world->n > 1) {
        snap_err("machine %s is one of the %u machines of its world: restored alone it would "
                 "break the world's time (a remote window's owner ahead of its reader, a "
                 "message or a cross-wire change sent and not in flight); restore the world "
                 "(uam_world_snapshot_restore)", uam_machine_name(m), m->world->n);
        return UAM_ERR_INVALID;
    }
    uam_status st = restore_prepare(m, s);
    if (st != UAM_OK)
        return st;
    if (m->world->rec)
        uam_record_before_restore_(m->world);   /* a recorder ends its log (record.h) */
    st = restore_apply(m, s);
    if (m->world->rec)
        uam_record_after_restore_(m->world);
    return st;
}

/* ---- files ---------------------------------------------------------------- */

/* Streaming checksum: independent of how the bytes are split into calls. */
typedef struct hasher {
    uint64_t h;
    uint8_t  buf[8];
    unsigned n;
} hasher;

static void hash_word(hasher *hs, uint64_t w)
{
    hs->h = (hs->h ^ w) * UINT64_C(0x9E3779B97F4A7C15);
    hs->h ^= hs->h >> 29;
}

static void hash_update(hasher *hs, const void *data, size_t len)
{
    const uint8_t *p = data;
    if (hs->n && len) {   /* first fill the bytes a call before left (fewer than 8) */
        const unsigned room = 8 - hs->n;
        const size_t   k    = len < room ? len : room;
        memcpy(hs->buf + hs->n, p, k);
        hs->n += (unsigned)k;
        p += k;
        len -= k;
        if (hs->n == 8) {
            uint64_t w;
            memcpy(&w, hs->buf, 8);
            hash_word(hs, w);
            hs->n = 0;
        }
    }
    for (; len >= 8; p += 8, len -= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        hash_word(hs, w);
    }
    if (len) {   /* fewer than 8 left; the buffer is empty here */
        memcpy(hs->buf, p, len);
        hs->n = (unsigned)len;
    }
}

static uint64_t hash_final(const hasher *hs)
{
    hasher t = *hs;
    uint64_t w = 0;
    memcpy(&w, t.buf, t.n);
    hash_word(&t, w ^ ((uint64_t)t.n << 56));
    return t.h;
}

static void hash_le(hasher *hs, uint64_t v)
{
    uint8_t b[8];
    for (unsigned i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    hash_update(hs, b, 8);
}

/* Where the digest sinks' records begin in a machine's state (save_media writes them
 * last, and "places" after them, save_places; the digest holds the places decoded), or its
 * end: each record is a u16 name length,
 * the name, a u64 payload length and the payload (state.c). */
static size_t media_at(const uint8_t *p, size_t len)
{
    size_t pos = 0;
    while (len - pos >= 10) {
        const size_t n = (size_t)p[pos] | (size_t)p[pos + 1] << 8;
        if (len - pos - 2 < n + 8)
            break;
        uint64_t plen = 0;
        for (unsigned i = 0; i < 8; i++)
            plen |= (uint64_t)p[pos + 2 + n + i] << (8 * i);
        const size_t q = pos + 2 + n + 8;
        if (plen > len - q)
            break;
        if (n > 8 && !memcmp(p + pos + 2, "backend/", 8) && plen && media_class(p[q]))
            return pos;
        if (n == 6 && !memcmp(p + pos + 2, "places", 6))
            return pos;
        pos = q + (size_t)plen;
    }
    return len;
}

uint64_t uam_snapshot_digest(const uam_snapshot *s)
{
    hasher hs = { .h = 0 };
    hash_le(&hs, s->pc);
    hash_le(&hs, s->icount);
    hash_le(&hs, s->now);
    /* a digest sink's chain is the host's record of what was presented, not the guest's */
    const size_t state_len = media_at(s->state, s->state_len);
    hash_le(&hs, state_len);
    hash_update(&hs, s->state, state_len);
    hash_le(&hs, s->n_regions);
    /* The spaces' names count only where the regions are of more than one space: a
     * machine of one space has the number it had before spaces were named. */
    bool spaces = false;
    for (uint32_t i = 1; i < s->n_regions && !spaces; i++)
        spaces = strcmp(s->regions[i].space, s->regions[0].space) != 0;
    for (uint32_t i = 0; i < s->n_regions; i++) {
        const snap_region *sr = &s->regions[i];
        hash_le(&hs, strlen(sr->name));
        hash_update(&hs, sr->name, strlen(sr->name));
        if (spaces) {
            hash_le(&hs, strlen(sr->space));
            hash_update(&hs, sr->space, strlen(sr->space));
        }
        hash_le(&hs, sr->base);
        hash_le(&hs, sr->size);
        hash_le(&hs, sr->kind);
        hash_le(&hs, sr->rom_mode);
        if (sr->shares >= 0) {   /* the store is counted with the region it shares */
            hash_le(&hs, UINT64_MAX);
            hash_le(&hs, (uint64_t)sr->shares);
            continue;
        }
        hash_le(&hs, sr->n_present);
        for (uint64_t p = 0, np = region_pages(sr->size); p < np; p++) {
            if (!test_bit(sr->present, p))
                continue;
            uint64_t off = p << UAM_PAGE_SHIFT;
            hash_le(&hs, p);
            hash_update(&hs, sr->data + off, (size_t)(sr->size - off < UAM_PAGE_SIZE ? sr->size - off
                                                                                     : UAM_PAGE_SIZE));
        }
    }
    /* The regions away from where sealing left them (the "places" record, decoded): where
     * each sits and whether it is enabled. In the record's order (the spaces in the order
     * placed, each one's regions in decode order), which is the machine's and not the order
     * the regions were moved in; a machine whose regions are where sealing left them
     * digests as before places were saved. */
    if (s->n_places) {
        hash_le(&hs, UINT64_C(0x706c61636573));   /* "places" */
        hash_le(&hs, s->n_places);
        for (uint32_t i = 0; i < s->n_places; i++) {
            const snap_place *p = &s->places[i];
            hash_le(&hs, strlen(p->space));
            hash_update(&hs, p->space, strlen(p->space));
            hash_le(&hs, strlen(p->name));
            hash_update(&hs, p->name, strlen(p->name));
            hash_le(&hs, p->nth);
            hash_le(&hs, p->base);
            hash_le(&hs, p->enabled);
        }
    }
    return hash_final(&hs);
}

typedef struct sfile {
    FILE    *f;
    hasher   hs;
    bool     err;
    uint64_t left;       /* load: the bytes of the file not read yet */
    size_t   long_str;   /* the length of a string too long for the format (save) or for
                          * the rest of the file (load) */
} sfile;

static void fput(sfile *sf, const void *p, size_t n)
{
    if (sf->err || !n)
        return;
    hash_update(&sf->hs, p, n);
    if (fwrite(p, 1, n, sf->f) != n)
        sf->err = true;
}

static void fput_le(sfile *sf, uint64_t v, unsigned n)
{
    uint8_t b[8];
    for (unsigned i = 0; i < n; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    fput(sf, b, n);
}

static void fput_str(sfile *sf, const char *s)
{
    size_t n = strlen(s);
    if (n > UINT16_MAX) {
        sf->long_str = n;
        sf->err = true;
        return;
    }
    fput_le(sf, n, 2);
    fput(sf, s, n);
}

/* One machine's part of a file: its name, then its brick list, its place, its state and its
 * regions. */
static void put_machine(sfile *sf, const uam_snapshot *s)
{
    fput_str(sf, s->machine);
    const uint32_t sealed = s->n_bricks - s->n_instr;
    fput_le(sf, sealed, 4);
    for (uint32_t i = 0; i < sealed; i++) {
        fput_le(sf, s->bricks[i].kind, 1);
        fput_str(sf, s->bricks[i].type);
        fput_str(sf, s->bricks[i].name);
    }
    fput_le(sf, s->n_instr, 4);
    for (uint32_t i = sealed; i < s->n_bricks; i++) {
        fput_str(sf, s->bricks[i].type);
        fput_str(sf, s->bricks[i].name);
    }
    fput_le(sf, s->pc, 8);
    fput_le(sf, s->icount, 8);
    fput_le(sf, s->now, 8);
    fput_le(sf, s->state_len, 8);
    fput(sf, s->state, s->state_len);
    fput_le(sf, s->n_regions, 4);
    for (uint32_t i = 0; i < s->n_regions; i++) {
        const snap_region *sr = &s->regions[i];
        fput_str(sf, sr->name);
        fput_str(sf, sr->space);
        fput_le(sf, sr->base, 8);
        fput_le(sf, sr->size, 8);
        fput_le(sf, sr->kind, 1);
        fput_le(sf, sr->rom_mode, 1);
        fput_le(sf, sr->shares >= 0, 1);
        if (sr->shares >= 0) {
            fput_str(sf, s->regions[sr->shares].space);
            fput_str(sf, s->regions[sr->shares].name);
            continue;
        }
        fput_le(sf, sr->n_present, 8);
        for (uint64_t p = 0, np = region_pages(sr->size); p < np; p++) {
            if (!test_bit(sr->present, p))
                continue;
            uint64_t off = p << UAM_PAGE_SHIFT;
            fput_le(sf, p, 8);
            fput(sf, sr->data + off, (size_t)(sr->size - off < UAM_PAGE_SIZE ? sr->size - off
                                                                             : UAM_PAGE_SIZE));
        }
    }
}

/* Write a file of format 5 (the layout above): n machines' parts, the world's time and
 * state; a temporary file next to `path`, renamed into place. */
static uam_status save_file(const char *path, const char *board, uint32_t n,
                            const uam_snapshot *const *parts, uint64_t time,
                            const uint8_t *state, size_t state_len)
{
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 8);
    if (!tmp)
        return UAM_ERR_NOMEM;
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    sfile sf = { .f = fopen(tmp, "wb"), .hs = { .h = 0 } };
    if (!sf.f) {
        snap_err("cannot create %s: %s", tmp, strerror(errno));
        free(tmp);
        return UAM_ERR_INVALID;
    }
    setvbuf(sf.f, NULL, _IOFBF, 1u << 20);

    fput(&sf, SNAP_MAGIC, 8);
    fput_le(&sf, SNAP_VERSION, 4);
    fput_le(&sf, 0, 4);
    fput_str(&sf, board);
    fput_le(&sf, n, 4);
    fput_le(&sf, time, 8);
    fput_le(&sf, state_len, 8);
    fput(&sf, state, state_len);
    for (uint32_t i = 0; i < n; i++)
        put_machine(&sf, parts[i]);
    uint64_t sum = hash_final(&sf.hs);
    fput_le(&sf, sum, 8);

    bool ok = !sf.err && fflush(sf.f) == 0;
    ok = fclose(sf.f) == 0 && ok;
    if (ok && rename(tmp, path) != 0)
        ok = false;
    if (!ok) {
        if (sf.long_str)
            snap_err("writing %s failed: a name of %zu bytes is longer than the format holds "
                     "(%u)", path, sf.long_str, (unsigned)UINT16_MAX);
        else
            snap_err("writing %s failed: %s", path, strerror(errno));
        remove(tmp);
    }
    free(tmp);
    return ok ? UAM_OK : UAM_ERR_INVALID;
}

uam_status uam_snapshot_save(const uam_snapshot *s, const char *path)
{
    clear_error();
    return save_file(path, s->board, 1, &s, s->wtime, NULL, 0);
}

/* Read n bytes; fails (and reads nothing) if the file has fewer left. */
static bool fget(sfile *sf, void *p, size_t n)
{
    if (sf->err || !n)
        return !sf->err;
    if (n > sf->left || fread(p, 1, n, sf->f) != n) {
        sf->err = true;
        return false;
    }
    sf->left -= n;
    hash_update(&sf->hs, p, n);
    return true;
}

static uint64_t fget_le(sfile *sf, unsigned n)
{
    uint8_t b[8] = { 0 };
    fget(sf, b, n);
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)b[i] << (8 * i);
    return v;
}

/* A string (u16 length, bytes). NULL with sf->err set if the file ends first; NULL with
 * *bad set if it holds a NUL (a corrupt file: no string the tree writes does). */
static char *fget_str(sfile *sf, bool *bad)
{
    size_t n = (size_t)fget_le(sf, 2);
    if (sf->err)
        return NULL;
    if (n > sf->left) {
        sf->long_str = n;
        sf->err = true;
        return NULL;
    }
    char *s = malloc(n + 1);
    if (!s) {
        sf->err = true;
        return NULL;
    }
    if (!fget(sf, s, n)) {
        free(s);
        return NULL;
    }
    s[n] = 0;
    if (strlen(s) != n) {
        *bad = true;
        free(s);
        return NULL;
    }
    return s;
}

/* Region sizes beyond this are taken as corruption, not as a request to map them (a
 * region's size is not bounded by the file: its all-zero pages are not stored). */
#define SNAP_MAX_REGION (UINT64_C(1) << 40)
/* Counts beyond these are taken as corruption whatever the file's size. */
#define SNAP_MAX_BRICKS  (1u << 20)
#define SNAP_MAX_REGIONS 4096u
/* The fewest bytes a brick, a region and a page take in the file. */
#define SNAP_BRICK_MIN  5u              /* kind, two empty strings */
#define SNAP_INSTR_MIN  4u              /* two empty strings */
#define SNAP_REGION_MIN 27u             /* name, space, base, size, kind, mode, shares,
                                         * two names or a page count */
#define SNAP_PAGE_MIN   9u              /* index, at least one byte */

/* The fewest bytes a machine's part takes before its brick list: its name and the brick
 * count. */
#define SNAP_MACHINE_MIN 6u
#define SNAP_MAX_MACHINES 4096u

/* Read one machine's part (put_machine) into s. UAM_OK; UAM_ERR_NOMEM; or UAM_ERR_INVALID
 * with why said in `why` (or sf->err set: truncated or unreadable). */
static uam_status get_machine(sfile *sf, uam_snapshot *s, char *why, size_t nwhy)
{
    bool bad = false;
    s->machine = fget_str(sf, &bad);
    if (!s->machine)
        goto fail_str;
    uint32_t nb = (uint32_t)fget_le(sf, 4);
    if (sf->err)
        return UAM_ERR_INVALID;
    if (nb > SNAP_MAX_BRICKS || (uint64_t)nb * SNAP_BRICK_MIN > sf->left) {
        snprintf(why, nwhy, "a brick count of %u is more than the file holds", (unsigned)nb);
        return UAM_ERR_INVALID;
    }
    s->bricks = calloc(nb ? nb : 1, sizeof(*s->bricks));
    if (!s->bricks)
        return UAM_ERR_NOMEM;
    s->n_bricks = nb;
    for (uint32_t i = 0; i < nb; i++) {
        snap_brick *b = &s->bricks[i];
        b->kind = (uint8_t)fget_le(sf, 1);
        b->type = sf->err ? NULL : fget_str(sf, &bad);
        b->name = b->type ? fget_str(sf, &bad) : NULL;
        if (!b->name)
            goto fail_str;
        if (b->kind > UAM_KIND_BACKEND || b->kind == UAM_KIND_INSTRUMENT) {
            snprintf(why, nwhy, "brick %u has %s kind (%u)", (unsigned)i,
                     b->kind == UAM_KIND_INSTRUMENT ? "an instrument's" : "an unknown",
                     (unsigned)b->kind);
            return UAM_ERR_INVALID;
        }
    }
    /* The altering instruments, after the sealed bricks. */
    uint32_t ni = (uint32_t)fget_le(sf, 4);
    if (sf->err)
        return UAM_ERR_INVALID;
    if (ni > SNAP_MAX_BRICKS - nb || (uint64_t)ni * SNAP_INSTR_MIN > sf->left) {
        snprintf(why, nwhy, "an instrument count of %u is more than the file holds", (unsigned)ni);
        return UAM_ERR_INVALID;
    }
    if (ni) {
        snap_brick *all = realloc(s->bricks, sizeof(*all) * (nb + ni));
        if (!all)
            return UAM_ERR_NOMEM;
        s->bricks = all;
        memset(&all[nb], 0, sizeof(*all) * ni);
        for (uint32_t i = nb; i < nb + ni; i++) {
            snap_brick *b = &all[i];
            s->n_bricks = i + 1;
            s->n_instr++;
            b->kind = UAM_KIND_INSTRUMENT;
            b->type = fget_str(sf, &bad);
            b->name = b->type ? fget_str(sf, &bad) : NULL;
            if (!b->name)
                goto fail_str;
        }
    }
    s->pc = fget_le(sf, 8);
    s->icount = fget_le(sf, 8);
    s->now = fget_le(sf, 8);
    uint64_t slen = fget_le(sf, 8);
    if (sf->err)
        return UAM_ERR_INVALID;
    if (slen > sf->left) {
        snprintf(why, nwhy, "a state of %llu bytes is more than the file holds",
                 (unsigned long long)slen);
        return UAM_ERR_INVALID;
    }
    s->state_len = (size_t)slen;
    s->state = malloc(s->state_len ? s->state_len : 1);
    if (!s->state)
        return UAM_ERR_NOMEM;
    if (!fget(sf, s->state, s->state_len))
        return UAM_ERR_INVALID;
    uint32_t nreg = (uint32_t)fget_le(sf, 4);
    if (sf->err)
        return UAM_ERR_INVALID;
    if (nreg > SNAP_MAX_REGIONS || (uint64_t)nreg * SNAP_REGION_MIN > sf->left) {
        snprintf(why, nwhy, "a region count of %u is more than the file holds", (unsigned)nreg);
        return UAM_ERR_INVALID;
    }
    s->regions = calloc(nreg ? nreg : 1, sizeof(*s->regions));
    if (!s->regions)
        return UAM_ERR_NOMEM;
    s->n_regions = nreg;
    for (uint32_t i = 0; i < nreg; i++) {
        snap_region *sr = &s->regions[i];
        char *name = fget_str(sf, &bad);
        char *space = name ? fget_str(sf, &bad) : NULL;
        if (!space) {
            free(name);
            goto fail_str;
        }
        uint64_t base = fget_le(sf, 8), size = fget_le(sf, 8);
        uint8_t kind = (uint8_t)fget_le(sf, 1);
        bool rom_mode = fget_le(sf, 1) != 0;
        uint64_t shares = fget_le(sf, 1);
        int32_t from = -1;
        if (!sf->err && shares == 1) {
            /* The region whose store it maps: an earlier one, with its own. */
            char *fs = fget_str(sf, &bad), *fn = fs ? fget_str(sf, &bad) : NULL;
            for (uint32_t j = 0; fn && j < i && from < 0; j++)
                if (!strcmp(s->regions[j].space, fs) && !strcmp(s->regions[j].name, fn))
                    from = (int32_t)j;
            bool got = fn != NULL;
            free(fs);
            free(fn);
            if (!got) {
                free(name);
                free(space);
                goto fail_str;
            }
            if (from < 0 || s->regions[from].shares >= 0 || s->regions[from].size != size
                || s->regions[from].kind != kind
                || (kind != UAM_REGION_RAM && kind != UAM_REGION_ROM)) {
                free(name);
                free(space);
                snprintf(why, nwhy, "region %u shares a store no earlier region of its size and "
                         "kind has (corrupt file)", (unsigned)i);
                return UAM_ERR_INVALID;
            }
        }
        if (sf->err) {
            free(name);
            free(space);
            return UAM_ERR_INVALID;
        }
        if (shares > 1) {
            free(name);
            free(space);
            snprintf(why, nwhy, "region %u has a sharing flag of %u", (unsigned)i,
                     (unsigned)shares);
            return UAM_ERR_INVALID;
        }
        if (size == 0 || size > SNAP_MAX_REGION) {
            free(name);
            free(space);
            snprintf(why, nwhy, "region %u has a size of 0x%llx", (unsigned)i,
                     (unsigned long long)size);
            return UAM_ERR_INVALID;
        }
        uam_status st = region_alloc(sr, name, space, base, size, from);
        free(name);
        free(space);
        if (st != UAM_OK)
            return st;
        sr->kind = kind;
        sr->rom_mode = rom_mode;
        if (from >= 0)
            continue;
        uint64_t npres = fget_le(sf, 8), np = region_pages(size), last = 0;
        if (sf->err)
            return UAM_ERR_INVALID;
        if (npres > np || npres > sf->left / SNAP_PAGE_MIN) {
            snprintf(why, nwhy, "region %u: a page count of %llu is more than %s", (unsigned)i,
                     (unsigned long long)npres, npres > np ? "the region has" : "the file holds");
            return UAM_ERR_INVALID;
        }
        for (uint64_t k = 0; k < npres; k++) {
            uint64_t p = fget_le(sf, 8);
            if (sf->err)
                return UAM_ERR_INVALID;
            if (p >= np || (k && p <= last)) {
                snprintf(why, nwhy, "corrupt page table");
                return UAM_ERR_INVALID;
            }
            last = p;
            uint64_t off = p << UAM_PAGE_SHIFT;
            if (!fget(sf, sr->data + off, (size_t)(size - off < UAM_PAGE_SIZE ? size - off
                                                                              : UAM_PAGE_SIZE)))
                return UAM_ERR_INVALID;
            set_bit(sr->present, p);
        }
        sr->n_present = npres;
    }
    return UAM_OK;

fail_str:
    if (bad)
        snprintf(why, nwhy, "a string holds a NUL byte (corrupt file)");
    else if (sf->long_str)
        snprintf(why, nwhy, "a string of %zu bytes is longer than the rest of the file",
                 sf->long_str);
    else if (!sf->err)
        return UAM_ERR_NOMEM;
    return UAM_ERR_INVALID;
}

void uam_world_snapshot_free(uam_world_snapshot *ws)
{
    if (!ws)
        return;
    for (uint32_t i = 0; ws->m && i < ws->n; i++)
        uam_snapshot_free(ws->m[i]);
    free(ws->m);
    free(ws->board);
    free(ws->state);
    free(ws->turns);
    free(ws);
}

static uam_status turns_decode(uam_world_snapshot *ws, char *why, size_t nwhy);

/* Read a file of format 5 into a world's snapshot; `one`: the file must be of one machine
 * (uam_snapshot_load). */
static uam_status load_file(const char *path, bool one, uam_world_snapshot **out)
{
    *out = NULL;
    sfile sf = { .f = fopen(path, "rb") };
    if (!sf.f) {
        snap_err("cannot open %s: %s", path, strerror(errno));
        return UAM_ERR_INVALID;
    }
    struct stat sb;
    if (fstat(fileno(sf.f), &sb) != 0 || !S_ISREG(sb.st_mode)) {
        snap_err("cannot load %s: not a regular file", path);
        fclose(sf.f);
        return UAM_ERR_INVALID;
    }
    sf.left = (uint64_t)sb.st_size;
    setvbuf(sf.f, NULL, _IOFBF, 1u << 20);
    uam_world_snapshot *ws = calloc(1, sizeof(*ws));
    char why[300] = "truncated or unreadable";
    uam_status st = UAM_ERR_INVALID;
    bool bad = false;
    if (!ws) {
        st = UAM_ERR_NOMEM;
        goto fail;
    }

    char magic[8];
    if (!fget(&sf, magic, 8) || memcmp(magic, SNAP_MAGIC, 8)) {
        snprintf(why, sizeof(why), "not a UAM snapshot");
        goto fail;
    }
    uint32_t version = (uint32_t)fget_le(&sf, 4);
    fget_le(&sf, 4);
    if (sf.err)
        goto fail;
    if (version != SNAP_VERSION) {
        if (version < SNAP_VERSION)
            snprintf(why, sizeof(why), "the file is from an older ember (format version %u; "
                     "this one reads version %u)", (unsigned)version, SNAP_VERSION);
        else
            snprintf(why, sizeof(why), "format version %u is not one this ember reads "
                     "(version %u)", (unsigned)version, SNAP_VERSION);
        goto fail;
    }
    ws->board = fget_str(&sf, &bad);
    if (!ws->board) {
        if (bad)
            snprintf(why, sizeof(why), "a string holds a NUL byte (corrupt file)");
        else if (sf.long_str)
            snprintf(why, sizeof(why), "a string of %zu bytes is longer than the rest of the "
                     "file", sf.long_str);
        goto fail;
    }
    const uint32_t n = (uint32_t)fget_le(&sf, 4);
    ws->time = fget_le(&sf, 8);
    const uint64_t wlen = fget_le(&sf, 8);
    if (sf.err)
        goto fail;
    if (!n || n > SNAP_MAX_MACHINES || (uint64_t)n * SNAP_MACHINE_MIN > sf.left) {
        snprintf(why, sizeof(why), "a machine count of %u is %s", (unsigned)n,
                 n ? "more than the file holds" : "none");
        goto fail;
    }
    if (one && n != 1) {
        snprintf(why, sizeof(why), "the file is a snapshot of a world of %u machines: load it "
                 "as a world's (uam_world_snapshot_load)", (unsigned)n);
        goto fail;
    }
    if (wlen > sf.left) {
        snprintf(why, sizeof(why), "a world state of %llu bytes is more than the file holds",
                 (unsigned long long)wlen);
        goto fail;
    }
    if (n == 1 && wlen) {
        snprintf(why, sizeof(why), "a world state of %llu bytes in a world of one machine "
                 "(corrupt file)", (unsigned long long)wlen);
        goto fail;
    }
    if (wlen) {
        ws->state_len = (size_t)wlen;
        if (!(ws->state = malloc(ws->state_len))) {
            st = UAM_ERR_NOMEM;
            goto fail;
        }
        if (!fget(&sf, ws->state, ws->state_len))
            goto fail;
    }
    if (!(ws->m = calloc(n, sizeof(*ws->m)))) {
        st = UAM_ERR_NOMEM;
        goto fail;
    }
    ws->n = n;
    for (uint32_t i = 0; i < n; i++) {
        uam_snapshot *s = ws->m[i] = calloc(1, sizeof(*s));
        if (!s || !(s->board = strdup(ws->board))) {
            st = UAM_ERR_NOMEM;
            goto fail;
        }
        char mwhy[200] = "truncated or unreadable";
        st = get_machine(&sf, s, mwhy, sizeof(mwhy));
        if (st != UAM_OK) {
            if (n > 1)
                snprintf(why, sizeof(why), "machine %u (%s): %s", (unsigned)i,
                         s->machine ? s->machine : "?", mwhy);
            else
                snprintf(why, sizeof(why), "%s", mwhy);
            goto fail;
        }
        if (!places_decode(s, mwhy, sizeof(mwhy))) {
            st = UAM_ERR_INVALID;
            snprintf(why, sizeof(why), "%s", mwhy);
            goto fail;
        }
        s->wtime = ws->time;
        s->id = new_snapshot_id();
    }
    if ((st = turns_decode(ws, why, sizeof(why))) != UAM_OK)
        goto fail;
    st = UAM_ERR_INVALID;
    uint64_t want = hash_final(&sf.hs);
    uint64_t sum = fget_le(&sf, 8);
    if (sf.err)
        goto fail;
    if (sum != want) {
        snprintf(why, sizeof(why), "checksum mismatch (corrupt file)");
        goto fail;
    }
    if (sf.left) {
        snprintf(why, sizeof(why), "%llu bytes after the checksum", (unsigned long long)sf.left);
        goto fail;
    }
    fclose(sf.f);
    *out = ws;
    return UAM_OK;

fail:
    if (st != UAM_ERR_NOMEM)
        snap_err("cannot load %s: %s", path, why);
    fclose(sf.f);
    uam_world_snapshot_free(ws);
    return st;
}

uam_status uam_snapshot_load(const char *path, uam_snapshot **out)
{
    *out = NULL;
    clear_error();
    uam_world_snapshot *ws;
    uam_status st = load_file(path, true, &ws);
    if (st != UAM_OK)
        return st;
    *out = ws->m[0];
    ws->m[0] = NULL;
    uam_world_snapshot_free(ws);
    return UAM_OK;
}

/* ---- one-shot helpers ----------------------------------------------------- */

uam_status uam_machine_save_snapshot(uam_machine *m, const char *path)
{
    uam_snapshot *s;
    uam_status st = uam_snapshot_take(m, &s);
    if (st != UAM_OK)
        return st;
    st = uam_snapshot_save(s, path);
    uam_snapshot_forget(m, s);
    uam_snapshot_free(s);
    return st;
}

uam_status uam_machine_load_snapshot(uam_machine *m, const char *path)
{
    uam_snapshot *s;
    uam_status st = uam_snapshot_load(path, &s);
    if (st != UAM_OK)
        return st;
    st = uam_snapshot_restore(m, s);
    uam_snapshot_forget(m, s);
    uam_snapshot_free(s);
    return st;
}

/* ---- a world's snapshot ----------------------------------------------------- */

/* Whether a world's snapshot may be taken or restored now (`what`: "taken", "restored"):
 * the world sealed, and, in a world of several machines, between two runs of the world:
 * no machine in the middle of an access through a remote window (its owner runs to the
 * access's time), none in its turn, none in a run. A world of one machine is as its machine:
 * a pc hook may take or restore its snapshot mid-run. */
static bool world_between_runs(uam_world *w, const char *what)
{
    if (!uam_world_sealed(w)) {
        snap_err("a world snapshot is %s of a sealed world: this one is not (uam_world_seal)",
                 what);
        return false;
    }
    const uam_runner *r = w->runner;
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        if (!m->remote_busy)
            continue;
        const char *owner = NULL;
        for (unsigned k = 0; r && k < r->n_win && !owner; k++)
            if (r->turns[r->win[k].reader].m == m && r->turns[r->win[k].owner].m->run.in_run)
                owner = uam_machine_name(r->turns[r->win[k].owner].m);
        snap_err("a world snapshot is %s between two runs of the world: machine %s is in the "
                 "middle of an access through a remote window, whose owner%s%s runs to the "
                 "access's time", what, uam_machine_name((uam_machine *)m), owner ? " " : "",
                 owner ? owner : "");
        return false;
    }
    if (w->n < 2)
        return true;
    char why[320];
    const char *thr = uam_threaded_snapshot_refusal(w, what, why, sizeof(why));
    if (thr) {
        snap_err("%s", thr);
        return false;
    }
    if (r && r->running >= 0) {
        snap_err("a world snapshot is %s between two runs of the world: machine %s is in its "
                 "turn (uam_world_run)", what, uam_machine_name(r->turns[r->running].m));
        return false;
    }
    for (unsigned i = 0; i < w->n; i++)
        if (w->machines[i]->run.in_run) {
            snap_err("a world snapshot is %s between two runs of the world: machine %s is in a "
                     "run (uam_machine_run)", what, uam_machine_name(w->machines[i]));
            return false;
        }
    return true;
}

/* Whether the hub's held message a goes after b in a snapshot's record "held". */
static bool held_after(const uam_link_hub *h, unsigned a, unsigned b)
{
    const char *ba, *bb, *ma, *mb;
    unsigned pa, pb;
    uam_link_msg x, y;
    uam_link_hub_held_get(h, a, &ba, &ma, &pa, &x);
    uam_link_hub_held_get(h, b, &bb, &mb, &pb, &y);
    const int c = strcmp(ba, bb);
    if (c)
        return c > 0;
    if (x.time != y.time)
        return x.time > y.time;
    if (x.src != y.src)
        return x.src > y.src;
    return x.seq > y.seq;
}

/* The world's state: in a world of several machines, each machine's turns as the record
 * "turn/NAME", in the order created: stopped, waiting, the reason it stopped, and the
 * messages that reached it since it began to wait (its node's count of them is not saved,
 * so the record holds the difference). A world of one machine saves none. Kept decoded
 * beside the stream (ws->turns), which restore puts back. */
static bool turns_save(uam_world *w, uam_world_snapshot *ws, uam_state_writer *wr)
{
    const uam_runner *r = w->runner;
    if (w->n < 2)
        return true;
    if (!(ws->turns = calloc(w->n, sizeof(*ws->turns))))
        return false;
    for (unsigned i = 0; i < r->n_turns; i++) {
        const uam_turn *t = &r->turns[i];
        char key[300];
        snprintf(key, sizeof(key), "turn/%s", uam_machine_name(t->m));
        const uint64_t got = t->m->link_node ? uam_link_node_received(t->m->link_node) : 0;
        snap_turn *st = &ws->turns[i];
        *st = (snap_turn){ .done = t->done, .parked = t->parked, .reason = (uint32_t)t->reason,
                           .unseen = t->parked ? got - t->seen : 0 };
        uam_state_begin(wr, key);
        uam_state_put_bool(wr, st->done);
        uam_state_put_bool(wr, st->parked);
        uam_state_put_u32(wr, st->reason);
        uam_state_put_u64(wr, st->unseen);
        uam_state_end(wr);
    }
    /* What the hub holds for a time, after the turns, and only when it holds any. */
    const unsigned nh = uam_link_hub_held_count(w->hub);
    if (nh) {
        unsigned *ord = calloc(nh, sizeof(*ord));
        if (!ord)
            return false;
        for (unsigned i = 0; i < nh; i++)
            ord[i] = i;
        /* In one order (by bus, time, sender and the sender's count): the hub holds them in
         * the order sent, which follows how the machines' turns fell, and settles them by bus,
         * time, key and sender alone, each sender's own in its order. */
        for (unsigned i = 1; i < nh; i++) {
            const unsigned c = ord[i];
            unsigned j = i;
            for (; j && held_after(w->hub, ord[j - 1], c); j--)
                ord[j] = ord[j - 1];
            ord[j] = c;
        }
        uam_state_begin(wr, "held");
        uam_state_put_u32(wr, nh);
        for (unsigned k = 0; k < nh; k++) {
            const char *bus, *member;
            unsigned port;
            uam_link_msg m;
            uam_link_hub_held_get(w->hub, ord[k], &bus, &member, &port, &m);
            uam_state_put_bytes(wr, bus, strlen(bus));
            uam_state_put_bytes(wr, member, strlen(member));
            uam_state_put_u32(wr, port);
            uam_state_put_u64(wr, m.time);
            uam_state_put_u64(wr, m.key);
            uam_state_put_u32(wr, m.flags);
            uam_state_put_u32(wr, m.kind);
            uam_state_put_u32(wr, m.src);
            uam_state_put_u32(wr, m.seq);
            uam_state_put_bytes(wr, m.data, m.len);
        }
        uam_state_end(wr);
        free(ord);
        ws->n_held = nh;
    }
    return true;
}

/* The record "held" of ws (ws->n_held messages), one message at a time: each checked against
 * hub h (apply false: its bus, and its sender's member and port on it, are there), or held
 * in h again in its order (apply true; the hub's own held dropped first). False, with why. */
static bool held_each(const uam_world_snapshot *ws, uam_link_hub *h, bool apply, char *why,
                      size_t nwhy)
{
    uam_state_reader *rd = uam_state_reader_new(ws->state, ws->state_len, NULL);
    if (!rd) {
        snprintf(why, nwhy, "out of memory");
        return false;
    }
    if (apply)
        uam_link_hub_held_drop(h);
    bool ok = true;
    const char *name;
    while (ok && (name = uam_state_next(rd))) {
        if (strcmp(name, "held")) {
            uam_state_skip(rd);
            continue;
        }
        const uint32_t n = uam_state_get_u32(rd);
        for (uint32_t i = 0; i < n && ok && uam_state_ok(rd); i++) {
            char bus[UAM_LINK_NAME_MAX], member[UAM_LINK_NAME_MAX];
            size_t lb = 0, lm = 0, ld = 0;
            const void *pb = uam_state_get_ref(rd, &lb), *pm = uam_state_get_ref(rd, &lm);
            uam_link_msg m = { 0 };
            const unsigned port = uam_state_get_u32(rd);
            m.time = uam_state_get_u64(rd);
            m.key = uam_state_get_u64(rd);
            m.flags = uam_state_get_u32(rd);
            m.kind = uam_state_get_u32(rd);
            m.src = uam_state_get_u32(rd);
            m.seq = uam_state_get_u32(rd);
            m.data = uam_state_get_ref(rd, &ld);
            m.len = (uint32_t)ld;
            if (!uam_state_ok(rd) || !pb || !pm || lb >= sizeof(bus) || lm >= sizeof(member)
                || ld > UAM_LINK_MAX_MSG) {
                snprintf(why, nwhy, "a corrupt world state: its held messages");
                ok = false;
                break;
            }
            memcpy(bus, pb, lb);
            bus[lb] = 0;
            memcpy(member, pm, lm);
            member[lm] = 0;
            const uam_status st = apply ? uam_link_hub_held_put(h, bus, member, port, &m)
                                        : uam_link_hub_held_put(h, bus, member, port, NULL);
            if (st != UAM_OK) {
                snprintf(why, nwhy, "a message held on bus %s from %s's port %u: %s", bus,
                         member, port, st == UAM_ERR_NOMEM ? "out of memory"
                         : "the world has no such bus, member or port");
                ok = false;
            }
        }
        uam_state_skip(rd);
    }
    if (ok && !uam_state_ok(rd)) {
        snprintf(why, nwhy, "a corrupt world state: %s", uam_state_error(rd));
        ok = false;
    }
    uam_state_reader_free(rd);
    return ok;
}

/* Decode a loaded file's world state into ws->turns: in a world of several machines one
 * record "turn/NAME" per machine, in its order, each of its machine; none in a world of
 * one. UAM_ERR_INVALID with why said, or UAM_ERR_NOMEM. */
static uam_status turns_decode(uam_world_snapshot *ws, char *why, size_t nwhy)
{
    if (ws->n < 2) {
        return UAM_OK;   /* load_file refused a world state beside one machine */
    }
    if (!ws->state_len) {
        snprintf(why, nwhy, "a world of %u machines without its turns", (unsigned)ws->n);
        return UAM_ERR_INVALID;
    }
    uam_state_reader *rd = uam_state_reader_new(ws->state, ws->state_len, NULL);
    if (!rd || !(ws->turns = calloc(ws->n, sizeof(*ws->turns)))) {
        uam_state_reader_free(rd);
        return UAM_ERR_NOMEM;
    }
    uam_status st = UAM_OK;
    unsigned i = 0;
    const char *name;
    while ((name = uam_state_next(rd))) {
        if (i == ws->n && !strcmp(name, "held") && !ws->n_held) {   /* after the turns */
            const uint32_t n = uam_state_get_u32(rd);
            if (uam_state_ok(rd) && (!n || n > SNAP_MAX_HELD))
                uam_state_fail(rd, "held: %u messages", (unsigned)n);
            ws->n_held = uam_state_ok(rd) ? n : 0;
            uam_state_skip(rd);
            if (!uam_state_ok(rd))
                break;
            continue;
        }
        if (i >= ws->n || strncmp(name, "turn/", 5) || strcmp(name + 5, ws->m[i]->machine)) {
            snprintf(why, nwhy, "the world state holds '%s' where %s%s", name,
                     i < ws->n ? "the turns of machine " : "the machines end",
                     i < ws->n ? ws->m[i]->machine : "");
            st = UAM_ERR_INVALID;
            break;
        }
        snap_turn *t = &ws->turns[i++];
        t->done = uam_state_get_bool(rd);
        t->parked = uam_state_get_bool(rd);
        t->reason = uam_state_get_u32(rd);
        t->unseen = uam_state_get_u64(rd);
        if (uam_state_ok(rd) && t->reason > UAM_STOP_UNMAPPED)
            uam_state_fail(rd, "%s: no stop reason %u", name, (unsigned)t->reason);
        uam_state_leave(rd, name);
        if (!uam_state_ok(rd))
            break;
    }
    if (st == UAM_OK && !uam_state_ok(rd)) {
        snprintf(why, nwhy, "a corrupt world state: %s", uam_state_error(rd));
        st = UAM_ERR_INVALID;
    }
    if (st == UAM_OK && i != ws->n) {
        snprintf(why, nwhy, "the world state holds the turns of %u machines of %u", i,
                 (unsigned)ws->n);
        st = UAM_ERR_INVALID;
    }
    uam_state_reader_free(rd);
    return st;
}

/* Put the turns of ws back (after the machines): a world of one machine runs, neither
 * stopped nor waiting, as its machine's restore leaves it. */
static void turns_restore(uam_world *w, const uam_world_snapshot *ws, const unsigned *ix)
{
    uam_runner *r = w->runner;
    for (unsigned i = 0; i < r->n_turns; i++) {
        uam_turn *t = &r->turns[i];
        if (!ws->turns) {
            t->done = t->parked = false;
            t->reason = UAM_STOP_NONE;
            t->seen = 0;
            continue;
        }
        unsigned k = 0;   /* the turn's machine, by its index in w; then ws's */
        while (k < w->n && w->machines[k] != t->m)
            k++;
        const snap_turn *st = &ws->turns[k < w->n ? ix[k] : i];
        const uint64_t got = t->m->link_node ? uam_link_node_received(t->m->link_node) : 0;
        t->done = st->done;
        t->parked = st->parked;
        t->reason = (uam_stop_reason)st->reason;
        t->seen = got - st->unseen;
    }
}

uam_status uam_world_snapshot_take(uam_world *w, uam_world_snapshot **out)
{
    *out = NULL;
    clear_error();
    if (!world_between_runs(w, "taken"))
        return UAM_ERR_INVALID;
    if (!w->n) {
        snap_err("the world has no machine");
        return UAM_ERR_INVALID;
    }
    const char *board = str_or_empty(w->machines[0]->board_name);
    for (unsigned i = 1; i < w->n; i++)
        if (strcmp(board, str_or_empty(w->machines[i]->board_name))) {
            snap_err("machines %s and %s name different boards ('%s', '%s'): a world snapshot "
                     "is of one board", uam_machine_name(w->machines[0]),
                     uam_machine_name(w->machines[i]), board,
                     str_or_empty(w->machines[i]->board_name));
            return UAM_ERR_INVALID;
        }
    uam_world_snapshot *ws = calloc(1, sizeof(*ws));
    uam_state_writer *wr = uam_state_writer_new(NULL);
    if (!ws || !wr || !(ws->m = calloc(w->n, sizeof(*ws->m))) || !(ws->board = strdup(board))) {
        uam_state_writer_free(wr);
        uam_world_snapshot_free(ws);
        return UAM_ERR_NOMEM;
    }
    ws->n = w->n;
    for (unsigned i = 0; i < w->n; i++) {
        uam_status st = uam_snapshot_take(w->machines[i], &ws->m[i]);
        if (st != UAM_OK) {
            for (unsigned k = 0; k < i; k++)
                uam_snapshot_forget(w->machines[k], ws->m[k]);
            uam_state_writer_free(wr);
            uam_world_snapshot_free(ws);
            return st;
        }
        world_baseline(w->machines[i]);
    }
    const bool turns = turns_save(w, ws, wr);
    size_t len;
    const uint8_t *data = uam_state_writer_data(wr, &len);
    if (!turns || !uam_state_writer_ok(wr) || (len && !(ws->state = malloc(len)))) {
        uam_world_snapshot_forget(w, ws);
        uam_state_writer_free(wr);
        uam_world_snapshot_free(ws);
        return UAM_ERR_NOMEM;
    }
    if (len)
        memcpy(ws->state, data, len);
    ws->state_len = len;
    uam_state_writer_free(wr);
    ws->time = uam_world_time(w);
    *out = ws;
    return UAM_OK;
}

/* Restore ws into w: every machine, or (changed) only those that something reached since
 * ws became their baseline (uam_world_snapshot_restore_changed); *restored: how many were. */
static uam_status world_restore(uam_world *w, const uam_world_snapshot *ws, bool changed,
                                unsigned *restored);

uam_status uam_world_snapshot_restore(uam_world *w, const uam_world_snapshot *ws)
{
    return world_restore(w, ws, false, NULL);
}

uam_status uam_world_snapshot_restore_changed(uam_world *w, const uam_world_snapshot *ws,
                                              unsigned *restored)
{
    return world_restore(w, ws, true, restored);
}

/*
 * Whether machine m stands as ws's part left it, so that restoring it would change nothing:
 * that part is its baseline (taken or restored there), nothing asked it to stop, no crossing
 * queue holds an event for it, its node received no message, and nothing marked it touched
 * (m->snap_touched, uam_machine_touch_) since. What marks it, in its run or from outside one:
 *   - running: a turn of the world's runner, a remote window's catch-up, the runner moving
 *     its clock, uam_machine_run called on it directly;
 *   - what crosses into it: a cross wire's change put in its inbox, a remote window's write
 *     to its memory (uam_remote_write too), a message injected into a port of its node
 *     (uam_link_port_inject), a message it sends (uam_link_send: its port's count);
 *   - memory and places: uam_space_write (the tools' writes, uam_debug_write and _space,
 *     the rules engine's), uam_space_read but a debug read (a device's read may change it),
 *     uam_space_dma_write, _load_bytes (the loader), _mark_dirty, _romd_dirty,
 *     _romd_set_mode, _region_move, _region_enable;
 *   - registers: uam_hart_reg_write, uam_hart_set_pc and uam_cpu_set_pc (gdb's, the rules
 *     engine's), uam_debug_reg_write (gdb's and the monitor's), uam_hart_steal;
 *   - lines, clocks, resets: uam_line_drive (a tool's line), uam_clock_node_set,
 *     uam_clock_gate and uam_clock_node_set_parent, uam_reset_domain_pulse,
 *     uam_machine_reset and every reset;
 *   - host input: uam_stream_input into a stream a device of it took (every backend's way
 *     in: consoles, network, input events, scripts, a replayer's entries, the monitor's
 *     `send`);
 *   - a board's own code: uam_machine_note_changed (the monitor calls it before a named
 *     input's fn).
 * Not marked: a board's host code that sets a device's fields, arms a timer or drives a
 * signal itself, between runs, without uam_machine_note_changed (its caller restores whole).
 */
static bool untouched(const uam_machine *m, const uam_snapshot *s)
{
    return m->snap_base == s->id && !m->snap_touched && !uam_run_stop_asked(&m->run)
        && !atomic_load_explicit(&m->xin_dirty, memory_order_relaxed)
        && (m->link_node ? uam_link_node_received(m->link_node) : 0) == m->snap_received;
}

/* "a, b, c" of the names of machines of w (snapshot: of ws) that `miss` marks. */
static const char *missing_text(char *buf, size_t n, const uam_world *w,
                                const uam_world_snapshot *ws, const bool *miss, unsigned count)
{
    size_t at = 0;
    unsigned k = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < count && at < n; i++) {
        if (!miss[i])
            continue;
        const char *name = w ? uam_machine_name(w->machines[i]) : ws->m[i]->machine;
        int c = snprintf(buf + at, n - at, "%s%s", k++ ? ", " : "", name);
        if (c < 0)
            break;
        at += (size_t)c;
    }
    return buf;
}

/* Match the machines of ws to those of w by name: ix[i] is the index in ws of w's machine
 * i. A world of one machine takes a snapshot of one machine whatever its name. False, said
 * (naming the machines): a machine of w without a part in ws, or a part of ws without a
 * machine in w. */
static bool world_match(uam_world *w, const uam_world_snapshot *ws, unsigned *ix)
{
    if (w->n == 1 && ws->n == 1) {
        ix[0] = 0;
        return true;
    }
    bool used_s[64] = { false }, miss_s[64] = { false }, *used = used_s, *miss = miss_s;
    if ((ws->n > UAM_ARRAY_LEN(used_s) || w->n > UAM_ARRAY_LEN(miss_s))
        && (!(used = calloc(ws->n ? ws->n : 1, sizeof(*used)))
            || !(miss = calloc(w->n > ws->n ? w->n : ws->n, sizeof(*miss))))) {
        if (used != used_s)
            free(used);
        snap_err("out of memory");
        return false;
    }
    unsigned n_miss = 0, n_extra = 0;
    for (unsigned i = 0; i < w->n; i++) {
        const char *name = uam_machine_name(w->machines[i]);
        unsigned k = 0;
        while (k < ws->n && (used[k] || strcmp(ws->m[k]->machine, name)))
            k++;
        if (k < ws->n) {
            used[k] = true;
            ix[i] = k;
        } else {
            miss[i] = true;
            n_miss++;
        }
    }
    char tw[200], ts[200];
    missing_text(tw, sizeof(tw), w, NULL, miss, w->n);
    for (unsigned k = 0; k < ws->n; k++)
        n_extra += !used[k];
    for (unsigned k = 0; k < ws->n; k++)
        miss[k] = !used[k];
    missing_text(ts, sizeof(ts), NULL, ws, miss, ws->n);
    if (n_miss || n_extra) {
        if (n_miss && n_extra)
            snap_err("machine%s %s of this world %s not in the snapshot, and its machine%s %s "
                     "%s not in this world (machines are matched by name)", n_miss > 1 ? "s" : "",
                     tw, n_miss > 1 ? "are" : "is", n_extra > 1 ? "s" : "", ts,
                     n_extra > 1 ? "are" : "is");
        else if (n_miss)
            snap_err("machine%s %s of this world %s not in the snapshot (of a world of %u "
                     "machine%s; machines are matched by name)", n_miss > 1 ? "s" : "", tw,
                     n_miss > 1 ? "are" : "is", (unsigned)ws->n, ws->n == 1 ? "" : "s");
        else
            snap_err("the snapshot's machine%s %s %s not in this world (of %u machine%s; "
                     "machines are matched by name)", n_extra > 1 ? "s" : "", ts,
                     n_extra > 1 ? "are" : "is", w->n, w->n == 1 ? "" : "s");
    }
    if (used != used_s)
        free(used);
    if (miss != miss_s)
        free(miss);
    return !n_miss && !n_extra;
}

/* world_restore with ws's machines matched (ix, world_match) and each sender's index here by
 * its index in ws (src). */
static uam_status world_restore_matched(uam_world *w, const uam_world_snapshot *ws,
                                        const unsigned *ix, const uint32_t *src, bool reordered,
                                        bool changed, unsigned *restored)
{
    if (w->n > 1 && !ws->turns) {
        snap_err("the snapshot holds no turns: it is not of a world of several machines");
        return UAM_ERR_INVALID;
    }
    /* Every machine checked before any changes; with `changed`, a machine that stands as its
     * part left it is skipped (each machine's restore is its own: the others' do not read
     * it). */
    bool keep[64] = { false }, *kp = keep;
    if (changed && w->n > UAM_ARRAY_LEN(keep) && !(kp = calloc(w->n, sizeof(*kp))))
        return UAM_ERR_NOMEM;
    for (unsigned i = 0; changed && w->n > 1 && i < w->n; i++)
        kp[i] = untouched(w->machines[i], ws->m[ix[i]]);
    for (unsigned i = 0; i < w->n; i++) {
        if (kp[i])
            continue;
        err_machine = w->n > 1 ? uam_machine_name(w->machines[i]) : NULL;
        uam_status st = w->machines[i]->nharts ? restore_prepare(w->machines[i], ws->m[ix[i]])
                                               : UAM_ERR_INVALID;
        err_machine = NULL;
        if (st != UAM_OK) {
            if (kp != keep)
                free(kp);
            return st;
        }
    }
    /* What the hub holds for a time (messages on an arbitrated bus not yet settled) is the
     * world's (its record "held"): checked here, put back after the machines. The nodes stay
     * attached (no port sees its link go down and up), and a machine that stands as its
     * part left it stays as it stands. */
    const bool held = w->n > 1 && w->hub && (ws->n_held || uam_link_hub_holds(w->hub));
    char hwhy[256];
    if (held && ws->n_held && !held_each(ws, w->hub, false, hwhy, sizeof(hwhy))) {
        snap_err("%s", hwhy);
        if (kp != keep)
            free(kp);
        return UAM_ERR_INVALID;
    }
    if (w->rec)
        uam_record_before_restore_(w);   /* a recorder ends its log (record.h) */
    if (reordered) {
        w->restore_src = src;   /* a cross wire's change in flight names its sender (wire.c) */
        w->restore_src_n = ws->n;
    }
    uam_status st = UAM_OK;
    for (unsigned i = 0; i < w->n && st == UAM_OK; i++) {
        if (kp[i])
            continue;
        err_machine = w->n > 1 ? uam_machine_name(w->machines[i]) : NULL;
        st = restore_apply(w->machines[i], ws->m[ix[i]]);
        err_machine = NULL;
        world_baseline(w->machines[i]);
        if (restored)
            ++*restored;
    }
    w->restore_src = NULL;
    w->restore_src_n = 0;
    if (kp != keep)
        free(kp);
    if (st == UAM_OK && held) {
        if (!ws->n_held)
            uam_link_hub_held_drop(w->hub);
        else if (!held_each(ws, w->hub, true, hwhy, sizeof(hwhy))) {
            snap_err("%s", hwhy);
            st = UAM_ERR_NOMEM;   /* checked before: only memory can fail here */
        }
    }
    if (st != UAM_OK)
        return st;
    uam_world_crossings_clear(w);   /* nothing in flight in a queue: it is in the receivers */
    turns_restore(w, ws, ix);
    /* A stop asked for after the snapshot belongs to the run that is undone. */
    uam_runner *r = w->runner;
    atomic_store_explicit(&r->stop, false, memory_order_relaxed);
    r->stopped = false;
    r->ended_by = r->end_pending = -1;
    uam_threaded_restored(w);   /* no machine stands ahead of a stop now */
    if (w->rec)
        uam_record_after_restore_(w);   /* ... and begins the next from here */
    return UAM_OK;
}

static uam_status world_restore(uam_world *w, const uam_world_snapshot *ws, bool changed,
                                unsigned *restored)
{
    if (restored)
        *restored = 0;
    clear_error();
    if (!world_between_runs(w, "restored"))
        return UAM_ERR_INVALID;
    /* Machines are matched by name, whatever order they were created in (a world of one
     * machine takes the snapshot of another name, as a machine's restore does). */
    unsigned ixs[64], *ix = ixs;
    uint32_t srcs[64], *src = srcs;
    const unsigned nmax = w->n > ws->n ? w->n : ws->n;
    if (nmax > UAM_ARRAY_LEN(ixs)
        && (!(ix = calloc(nmax, sizeof(*ix))) || !(src = calloc(nmax, sizeof(*src))))) {
        if (ix != ixs)
            free(ix);
        return UAM_ERR_NOMEM;
    }
    uam_status st = UAM_ERR_INVALID;
    if (world_match(w, ws, ix)) {
        bool reordered = false;
        for (unsigned i = 0; i < w->n; i++) {
            src[ix[i]] = i;
            reordered |= ix[i] != i;
        }
        st = world_restore_matched(w, ws, ix, src, reordered, changed, restored);
    }
    if (ix != ixs) {
        free(ix);
        free(src);
    }
    return st;
}

void uam_world_snapshot_forget(uam_world *w, const uam_world_snapshot *ws)
{
    for (unsigned i = 0; i < w->n; i++) {
        const uam_snapshot *s = NULL;   /* its part: by name (a world of one: the one part) */
        for (unsigned k = 0; ws && k < ws->n && !s; k++)
            if ((w->n == 1 && ws->n == 1) || !strcmp(ws->m[k]->machine,
                                                     uam_machine_name(w->machines[i])))
                s = ws->m[k];
        uam_snapshot_forget(w->machines[i], s);
    }
}

uint64_t uam_world_snapshot_digest(const uam_world_snapshot *ws)
{
    if (ws->n == 1 && !ws->state_len)   /* a world of one machine: its machine's */
        return uam_snapshot_digest(ws->m[0]);
    hasher hs = { .h = 0 };
    hash_le(&hs, ws->n);
    for (uint32_t i = 0; i < ws->n; i++)
        hash_le(&hs, uam_snapshot_digest(ws->m[i]));
    hash_le(&hs, ws->state_len);
    hash_update(&hs, ws->state, ws->state_len);
    return hash_final(&hs);
}

uam_status uam_world_snapshot_save(const uam_world_snapshot *ws, const char *path)
{
    clear_error();
    return save_file(path, ws->board, ws->n, (const uam_snapshot *const *)ws->m, ws->time,
                     ws->state, ws->state_len);
}

uam_status uam_world_snapshot_load(const char *path, uam_world_snapshot **out)
{
    clear_error();
    return load_file(path, false, out);
}

unsigned uam_world_snapshot_nmachines(const uam_world_snapshot *ws) { return ws->n; }

const uam_snapshot *uam_world_snapshot_machine(const uam_world_snapshot *ws, unsigned i)
{
    return i < ws->n ? ws->m[i] : NULL;
}

uint64_t uam_world_snapshot_time(const uam_world_snapshot *ws) { return ws->time; }

uam_status uam_world_save_snapshot(uam_world *w, const char *path)
{
    uam_world_snapshot *ws;
    uam_status st = uam_world_snapshot_take(w, &ws);
    if (st != UAM_OK)
        return st;
    st = uam_world_snapshot_save(ws, path);
    uam_world_snapshot_forget(w, ws);
    uam_world_snapshot_free(ws);
    return st;
}

uam_status uam_world_load_snapshot(uam_world *w, const char *path)
{
    uam_world_snapshot *ws;
    uam_status st = uam_world_snapshot_load(path, &ws);
    if (st != UAM_OK)
        return st;
    st = uam_world_snapshot_restore(w, ws);
    uam_world_snapshot_forget(w, ws);
    uam_world_snapshot_free(ws);
    return st;
}
