/*
 * bus.c - Region map, priorities, device byte order, ROMD, aliases, software
 * TLB, watchpoints, code-page tracking (uam/bus.h).
 */
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "uam/bus.h"
#include "uam/device.h"
#include "uam/hot.h"

/* bus maps dev. A device placed in no machine (a register view) learns the machine whose
 * spaces map it, where uam_device_access looks for its record; buses of a second machine
 * mapping it are refused. A bus outside any machine teaches it nothing. */
static uam_status adopt(const uam_bus *bus, uam_device *dev)
{
    if (!dev || dev->brick.machine || !bus->machine)
        return UAM_OK;
    if (dev->home && dev->home != bus->machine) {
        uam_log(UAM_LOG_ERROR, "bus", "%s: mapped in the spaces of one machine already; a "
                "device placed in no machine is mapped by one machine's spaces only",
                dev->brick.name ? dev->brick.name : "?");
        return UAM_ERR_INVALID;
    }
    dev->home = bus->machine;
    return UAM_OK;
}

void uam_bus_init(uam_bus *bus)
{
    memset(bus, 0, sizeof(*bus));
    bus->next_watch_id = 1;
    bus->seq = &bus->gen_seq;
}

static bool has_backing(const uam_region *r)
{
    return r->kind == UAM_REGION_RAM || r->kind == UAM_REGION_ROM || r->kind == UAM_REGION_ROMD;
}

static void store_free(uam_store *s)
{
    if (s->host)
        munmap(s->host, s->size);
    free(s->page_gen);
    free(s->code_page);
    free(s->code_lines);
    free(s->dirty);
    free(s->written);
    free(s->lazy);
    free(s->maps);
    free(s);
}

/* What changes in a store after it is made (its count of code pages, the written and lazy
 * bitmaps, whether more than one region maps it), into every region that maps it. */
static void store_sync(const uam_store *s)
{
    for (uint32_t i = 0; i < s->n_maps; i++) {
        uam_region *r = s->maps[i].r;
        r->n_code_pages = s->n_code_pages;
        r->written = s->written;
        r->lazy = s->lazy;
        r->shared = s->n_maps > 1;
    }
}

/* Region r of bus no longer maps its store: the last region to go frees it. */
static void store_unmap(uam_store *s, const uam_bus *bus, const uam_region *r)
{
    for (uint32_t i = 0; i < s->n_maps; i++)
        if (s->maps[i].r == r) {
            memmove(&s->maps[i], &s->maps[i + 1], sizeof(*s->maps) * (s->n_maps - i - 1));
            s->n_maps--;
            break;
        }
    if (s->lazy_bus == bus)
        s->lazy_bus = NULL;
    if (!s->n_maps)
        store_free(s);
    else
        store_sync(s);
}

/* A region over store s, its per-page state the store's. */
static void region_over(uam_region *r, uam_store *s)
{
    r->host = s->host;
    r->store = s;
    r->page_gen = s->page_gen;
    r->code_page = s->code_page;
    r->code_lines = s->code_lines;
    r->n_code_pages = s->n_code_pages;
    r->dirty = s->dirty;
    r->written = s->written;
    r->lazy = s->lazy;
}

/* A region and the copy of its name. */
static void region_free(uam_region *r)
{
    free((char *)r->name);
    free(r);
}

void uam_bus_fini(uam_bus *bus)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (r->store)
            store_unmap(r->store, bus, r);
        region_free(r);
    }
    free(bus->regions);
    free(bus->watches);
    uam_subs_free(&bus->dev_obs);
    uam_subs_free(&bus->dma_obs);
    free(bus->code_hooks);
    memset(bus, 0, sizeof(*bus));
}

/* Is page p of r waiting for its first access to fill it? (r->lazy is set.) */
static inline bool lazy_page(const uam_region *r, uint64_t p)
{
    return (r->lazy[p >> 6] >> (p & 63)) & 1;
}

static void tlb_flush(uam_bus *bus)
{
    bus->direct_gen++;
    bus->code_gen++;
    memset(bus->tlb, 0, sizeof(bus->tlb));
    memset(bus->sub, 0, sizeof(bus->sub));
}

static bool overlaps(uint64_t a, uint64_t asize, uint64_t b, uint64_t bsize)
{
    return a <= b + bsize - 1 && b <= a + asize - 1;
}

/* ---- region map -------------------------------------------------------- */

/* Tell every code-write subscriber (uam_code_write_fn). */
static void code_changed(uam_bus *bus, uint64_t page)
{
    for (uint32_t i = 0; i < bus->n_code_hooks; i++)
        bus->code_hooks[i].fn(bus->code_hooks[i].ctx, page);
}

/* The map or the watches changed (page: the first page concerned). Translated code may
 * assume what no longer holds - chained translations bypass the lookup that would
 * revalidate them, and the JIT's data TLB may hold a page that must now take the slow
 * path - so every executor drops its links and ends the block it is running. */
static void map_changed(uam_bus *bus, uint64_t page)
{
    tlb_flush(bus);
    code_changed(bus, page);
}

/* What regions decode changed (one added, enabled, disabled, moved or removed): besides
 * map_changed, a new map generation, which every page no one region holds whole has in
 * its generation (uam_bus_page_gen). */
static void regions_changed(uam_bus *bus, uint64_t page)
{
    bus->map_gen = ++*bus->seq;
    map_changed(bus, page);
}

static uam_status add_region(uam_bus *bus, const uam_region *proto, uam_region **out)
{
    if (proto->size == 0 || proto->base + proto->size - 1 < proto->base)
        return UAM_ERR_INVALID;
    uint32_t pos = bus->n_regions;
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        const uam_region *o = bus->regions[i];
        if (o->prio == proto->prio && !o->disabled && !proto->disabled
            && overlaps(proto->base, proto->size, o->base, o->size)) {
            uam_log(UAM_LOG_ERROR, "bus", "region %s overlaps %s at the same priority (%d)",
                    proto->name, o->name, o->prio);
            return UAM_ERR_INVALID;
        }
        if (pos == bus->n_regions && o->prio < proto->prio)
            pos = i;
    }
    if (bus->n_regions == bus->cap_regions) {
        uint32_t ncap = bus->cap_regions ? bus->cap_regions * 2 : 8;
        uam_region **nr = realloc(bus->regions, sizeof(*nr) * ncap);
        if (!nr)
            return UAM_ERR_NOMEM;
        bus->regions = nr;
        bus->cap_regions = ncap;
    }
    uam_status st = adopt(bus, proto->dev);
    if (st != UAM_OK)
        return st;
    /* The region's name is its own: the caller's may be in a buffer gone once this
     * returns. */
    char *name = proto->name ? strdup(proto->name) : NULL;
    uam_region *r = malloc(sizeof(*r));
    if (!r || (proto->name && !name)) {
        free(r);
        free(name);
        return UAM_ERR_NOMEM;
    }
    *r = *proto;
    r->name = name;
    r->seal_idx = UINT32_MAX;   /* (until sealed: uam_bus_seal_places) */
    r->seal_disabled = r->disabled;
    r->moved = false;
    memmove(&bus->regions[pos + 1], &bus->regions[pos], sizeof(*bus->regions) * (bus->n_regions - pos));
    bus->regions[pos] = r;
    bus->n_regions++;
    regions_changed(bus, r->base & UAM_PAGE_MASK);
    if (out)
        *out = r;
    return UAM_OK;
}

/* Room in s's maps for one more region. */
static bool store_room(uam_store *s)
{
    uam_store_map *m = realloc(s->maps, sizeof(*m) * (s->n_maps + 1));
    if (!m)
        return false;
    s->maps = m;
    return true;
}

static uam_status map_backed(uam_bus *bus, const uam_region *proto, const void *data, size_t len,
                             uam_region **out)
{
    uam_region r = *proto;
    uint64_t npages = (r.size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT;
    uam_store *s = calloc(1, sizeof(*s));
    if (!s)
        return UAM_ERR_NOMEM;

    /* Anonymous mapping: zero-filled and populated lazily, so large RAM is cheap. */
    void *host = mmap(NULL, r.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                      -1, 0);
    if (host == MAP_FAILED) {
        free(s);
        return UAM_ERR_NOMEM;
    }
    s->host = host;
    s->size = r.size;
    s->page_gen = calloc(npages, sizeof(uint64_t));
    s->code_page = calloc(npages, 1);
    s->code_lines = calloc(npages, sizeof(uint64_t));
    s->dirty = calloc((npages + 63) / 64, sizeof(uint64_t));
    if (!s->page_gen || !s->code_page || !s->code_lines || !s->dirty || !store_room(s)) {
        store_free(s);
        return UAM_ERR_NOMEM;
    }
    if (data && len)
        memcpy(s->host, data, len < r.size ? len : r.size);
    /* Generations of their own, one per page: a page that comes to resolve to another
     * region, or to another page of this one (a remap), never matches code translated
     * from what it showed before. */
    for (uint64_t i = 0; i < npages; i++)
        s->page_gen[i] = ++*bus->seq;
    region_over(&r, s);

    uam_region *nr;
    uam_status st = add_region(bus, &r, &nr);
    if (st != UAM_OK) {
        store_free(s);
        return st;
    }
    s->maps[s->n_maps++] = (uam_store_map){ .bus = bus, .r = nr };
    if (out)
        *out = nr;
    return UAM_OK;
}

uam_status uam_bus_map_shared(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                              uam_region *from, const uam_map_attrs *attrs, uam_region **out)
{
    if (!from || (from->kind != UAM_REGION_RAM && from->kind != UAM_REGION_ROM) || !from->store) {
        uam_log(UAM_LOG_ERROR, "bus", "region %s: shares the store of a RAM or ROM region, and "
                "%s is not one", name ? name : "?", from && from->name ? from->name : "?");
        return UAM_ERR_INVALID;
    }
    if (size != from->size) {
        uam_log(UAM_LOG_ERROR, "bus", "region %s: shares all of %s, 0x%llx bytes, not 0x%llx",
                name ? name : "?", from->name ? from->name : "?",
                (unsigned long long)from->size, (unsigned long long)size);
        return UAM_ERR_INVALID;
    }
    uam_store *s = from->store;
    if (!store_room(s))
        return UAM_ERR_NOMEM;
    uam_region r = { .name = name, .base = base, .size = size, .kind = from->kind,
                     .prio = attrs ? attrs->prio : 0, .disabled = attrs && attrs->disabled };
    region_over(&r, s);
    uam_region *nr;
    uam_status st = add_region(bus, &r, &nr);
    if (st != UAM_OK)
        return st;
    /* A write through this bus is seen as the store's other buses see theirs. */
    for (uint32_t i = 0; i < s->n_maps; i++)
        if (s->maps[i].bus->track_dirty && !bus->track_dirty) {
            bus->track_dirty = true;
            bus->write_gen++;
        }
    s->maps[s->n_maps++] = (uam_store_map){ .bus = bus, .r = nr };
    store_sync(s);
    if (out)
        *out = nr;
    return UAM_OK;
}

uam_status uam_bus_map_ram_ex(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                              const uam_map_attrs *attrs, uam_region **out)
{
    uam_region r = { .name = name, .base = base, .size = size, .kind = UAM_REGION_RAM,
                     .prio = attrs ? attrs->prio : 0, .disabled = attrs && attrs->disabled };
    return map_backed(bus, &r, NULL, 0, out);
}

uam_status uam_bus_map_ram(uam_bus *bus, const char *name, uint64_t base, uint64_t size)
{
    uam_region r = { .name = name, .base = base, .size = size, .kind = UAM_REGION_RAM };
    return map_backed(bus, &r, NULL, 0, NULL);
}

uam_status uam_bus_map_rom(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                           const void *data, size_t len)
{
    uam_region r = { .name = name, .base = base, .size = size, .kind = UAM_REGION_ROM };
    return map_backed(bus, &r, data, len, NULL);
}

uam_status uam_bus_map_mmio_ex(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                               uam_device *dev, const uam_map_attrs *attrs)
{
    if (!dev)
        return UAM_ERR_INVALID;
    uam_region r = { .name = name, .base = base, .size = size, .kind = UAM_REGION_MMIO, .dev = dev,
                     .prio = attrs ? attrs->prio : 0, .endian = attrs ? attrs->endian : 0,
                     .disabled = attrs && attrs->disabled };
    return add_region(bus, &r, NULL);
}

uam_status uam_bus_map_mmio(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                            uam_device *dev)
{
    return uam_bus_map_mmio_ex(bus, name, base, size, dev, NULL);
}

uam_status uam_bus_map_romd(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                            uam_device *dev, const void *data, size_t len,
                            const uam_map_attrs *attrs, uam_region **out)
{
    if (!dev)
        return UAM_ERR_INVALID;
    uam_region r = { .name = name, .base = base, .size = size, .kind = UAM_REGION_ROMD, .dev = dev,
                     .rom_mode = true, .prio = attrs ? attrs->prio : 0,
                     .disabled = attrs && attrs->disabled,
                     .endian = attrs ? attrs->endian : 0 };
    return map_backed(bus, &r, data, len, out);
}

uam_status uam_bus_map_alias(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                             const uam_region *target, uint64_t offset, const uam_map_attrs *attrs)
{
    if (!target)
        return UAM_ERR_INVALID;
    if (target->kind == UAM_REGION_ALIAS) {   /* alias of an alias: flatten */
        offset += target->target_off;
        target = target->target;
    }
    if (offset > target->size || size > target->size - offset)
        return UAM_ERR_INVALID;
    uam_region r = { .name = name, .base = base, .size = size, .kind = UAM_REGION_ALIAS,
                     .target = (uam_region *)target, .target_off = offset,
                     .prio = attrs ? attrs->prio : 0, .disabled = attrs && attrs->disabled };
    return add_region(bus, &r, NULL);
}

void uam_bus_set_unmapped(uam_bus *bus, uam_device *dev)
{
    if (adopt(bus, dev) != UAM_OK)
        return;   /* refused, logged: the bus keeps what it had */
    bus->unmapped = dev;
}

uam_status uam_bus_add_code_write_hook(uam_bus *bus, uam_code_write_fn fn, void *ctx)
{
    if (!fn)
        return UAM_ERR_INVALID;
    for (uint32_t i = 0; i < bus->n_code_hooks; i++)
        if (bus->code_hooks[i].fn == fn && bus->code_hooks[i].ctx == ctx)
            return UAM_OK;
    if (bus->n_code_hooks == bus->cap_code_hooks) {
        uint32_t ncap = bus->cap_code_hooks ? bus->cap_code_hooks * 2 : 4;
        uam_code_write_hook *nh = realloc(bus->code_hooks, sizeof(*nh) * ncap);
        if (!nh)
            return UAM_ERR_NOMEM;
        bus->code_hooks = nh;
        bus->cap_code_hooks = ncap;
    }
    bus->code_hooks[bus->n_code_hooks++] = (uam_code_write_hook){ .fn = fn, .ctx = ctx };
    return UAM_OK;
}

bool uam_bus_remove_code_write_hook(uam_bus *bus, uam_code_write_fn fn, void *ctx)
{
    for (uint32_t i = 0; i < bus->n_code_hooks; i++) {
        if (bus->code_hooks[i].fn != fn || bus->code_hooks[i].ctx != ctx)
            continue;
        memmove(&bus->code_hooks[i], &bus->code_hooks[i + 1],
                sizeof(*bus->code_hooks) * (bus->n_code_hooks - i - 1));
        bus->n_code_hooks--;
        return true;
    }
    return false;
}

uam_region *uam_bus_region(uam_bus *bus, const char *name)
{
    for (uint32_t i = 0; i < bus->n_regions; i++)
        if (bus->regions[i]->name && strcmp(bus->regions[i]->name, name) == 0)
            return bus->regions[i];
    return NULL;
}

/* ---- watchpoints ------------------------------------------------------- */

int uam_bus_add_watch(uam_bus *bus, uint64_t base, uint64_t size, unsigned kinds,
                      uam_watch_fn fn, void *ctx)
{
    if (!fn || !size || !kinds)
        return -1;
    if (bus->n_watches == bus->cap_watches) {
        uint32_t ncap = bus->cap_watches ? bus->cap_watches * 2 : 4;
        uam_watch *nw = realloc(bus->watches, sizeof(*nw) * ncap);
        if (!nw)
            return -1;
        bus->watches = nw;
        bus->cap_watches = ncap;
    }
    int id = bus->next_watch_id++;
    bus->watches[bus->n_watches++] = (uam_watch){ .id = id, .base = base, .size = size,
                                                  .kinds = kinds, .fn = fn, .ctx = ctx };
    map_changed(bus, base & UAM_PAGE_MASK);  /* watched pages must take the slow path */
    return id;
}

static void no_watch_fn(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    (void)ctx; (void)addr; (void)size; (void)is_write; (void)val;
}

int uam_bus_add_check(uam_bus *bus, uint64_t base, uint64_t size, unsigned kinds,
                      uam_watch_check_fn check, void *ctx)
{
    if (!check || (kinds & ~(unsigned)(UAM_WATCH_READ | UAM_WATCH_WRITE)))
        return -1;
    int id = uam_bus_add_watch(bus, base, size, kinds | UAM_WATCH_CHECK, no_watch_fn, ctx);
    if (id >= 0)
        bus->watches[bus->n_watches - 1].check = check;
    return id;
}

bool uam_bus_remove_watch(uam_bus *bus, int id)
{
    for (uint32_t i = 0; i < bus->n_watches; i++) {
        if (bus->watches[i].id == id) {
            memmove(&bus->watches[i], &bus->watches[i + 1],
                    sizeof(*bus->watches) * (bus->n_watches - i - 1));
            bus->n_watches--;
            /* No block need end: an access the slow path no longer has to take is
             * still served correctly there. */
            tlb_flush(bus);
            return true;
        }
    }
    return false;
}

static bool watched(const uam_bus *bus, uint64_t base, uint64_t size)
{
    for (uint32_t i = 0; i < bus->n_watches; i++)
        if (overlaps(base, size, bus->watches[i].base, bus->watches[i].size))
            return true;
    return false;
}

/* A UAM_WATCH_FAULT watch of the matching direction turns its range into a guard: the
 * overlapping access faults instead of returning/storing data. Every such watch it
 * overlaps is told first (`val`: the value a write would have stored; 0 for a read). */
static bool guard_hit(uam_bus *bus, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    unsigned dir = is_write ? UAM_WATCH_WRITE : UAM_WATCH_READ;
    bool hit = false;
    for (uint32_t i = 0; i < bus->n_watches; i++) {
        const uam_watch *w = &bus->watches[i];
        if (!(w->kinds & (UAM_WATCH_FAULT | UAM_WATCH_CHECK)) || !(w->kinds & dir)
            || !overlaps(addr, size, w->base, w->size))
            continue;
        if (w->kinds & UAM_WATCH_CHECK) {
            hit |= w->check(w->ctx, addr, size, is_write, val);
        } else {
            w->fn(w->ctx, addr, size, is_write, val);
            hit = true;
        }
    }
    return hit;
}

static void fire_watches(uam_bus *bus, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    for (uint32_t i = 0; i < bus->n_watches; i++) {
        const uam_watch *w = &bus->watches[i];
        if ((w->kinds & (is_write ? UAM_WATCH_WRITE : UAM_WATCH_READ)) && !(w->kinds & UAM_WATCH_CHECK)
            && overlaps(addr, size, w->base, w->size))
            w->fn(w->ctx, addr, size, is_write, val);
    }
}

/* ---- lookup ------------------------------------------------------------ */

typedef enum { RES_ONE, RES_SPLIT, RES_NONE } res_kind;

typedef struct hit {
    uam_region *r;       /* resolved region (never an alias) */
    uint64_t    off;     /* offset of the access within r */
    bool        watched; /* a watchpoint intersects the access */
} hit;

/* The highest-priority region containing addr, as mapped (may be an alias). */
static uam_region *winner(const uam_bus *bus, uint64_t addr, uint32_t *idx)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (!r->disabled && addr - r->base < r->size) {
            if (idx)
                *idx = i;
            return r;
        }
    }
    return NULL;
}

/* Does any region before position `upto` (higher priority) intersect the range? */
static bool shadowed(const uam_bus *bus, uint32_t upto, uint64_t base, uint64_t size)
{
    for (uint32_t i = 0; i < upto; i++)
        if (!bus->regions[i]->disabled && overlaps(base, size, bus->regions[i]->base, bus->regions[i]->size))
            return true;
    return false;
}

/*
 * The run of bytes from addr, at most `limit` (> 0), that one region serves: the region
 * decoded at addr, up to its end or to the first higher-priority region after addr.
 * *r: the region the bytes are in (an alias's target), NULL where nothing is mapped at
 * addr (the run then ends where the next region begins); *off: addr's offset in it.
 */
static uint64_t segment(const uam_bus *bus, uint64_t addr, uint64_t limit, uam_region **r,
                        uint64_t *off)
{
    uint32_t idx = 0;
    uam_region *w = winner(bus, addr, &idx);
    uint64_t n = limit;
    if (!w)
        idx = bus->n_regions;
    else if (w->size - (addr - w->base) < n)
        n = w->size - (addr - w->base);
    for (uint32_t i = 0; i < idx; i++) {
        const uam_region *o = bus->regions[i];
        if (!o->disabled && o->base > addr && o->base - addr < n)
            n = o->base - addr;
    }
    *r = NULL;
    *off = 0;
    if (w) {
        *r = w->kind == UAM_REGION_ALIAS ? w->target : w;
        *off = addr - w->base + (w->kind == UAM_REGION_ALIAS ? w->target_off : 0);
    }
    return n;
}

/*
 * Resolve an access of `size` bytes at addr. RES_ONE: one region serves the
 * whole access. RES_SPLIT: the access spans regions (serve it bytewise).
 * RES_NONE: nothing is mapped at any of its bytes.
 */
UAM_HOT("60_bus")
static res_kind resolve(uam_bus *bus, uint64_t addr, unsigned size, hit *h)
{
    const uint64_t page = addr & UAM_PAGE_MASK;
    const unsigned slot = (unsigned)(page >> UAM_PAGE_SHIFT) & (UAM_BUS_TLB_SIZE - 1);
    const uint64_t end = addr + size - 1;

    if (bus->tlb[slot].r && bus->tlb[slot].page == page && (end & UAM_PAGE_MASK) == page) {
        h->r = bus->tlb[slot].r;
        h->off = addr - bus->tlb[slot].origin;
        h->watched = false;  /* watched pages are never cached */
        return RES_ONE;
    }
    /* Regions that do not own a whole page (I/O ports, small register blocks) have a
     * cache of their own, keyed by the address's 8-byte granule. */
    const unsigned sub = (unsigned)(addr >> 3) & (UAM_BUS_SUB_SIZE - 1);
    if (bus->sub[sub].r && addr >= bus->sub[sub].lo && end <= bus->sub[sub].hi && end >= addr) {
        h->r = bus->sub[sub].r;
        h->off = addr - bus->sub[sub].origin;
        h->watched = false;  /* watched ranges are never cached */
        return RES_ONE;
    }

    uint32_t idx = 0;
    uam_region *w = winner(bus, addr, &idx);
    if (!w) {
        for (uint32_t i = 0; i < bus->n_regions; i++)
            if (!bus->regions[i]->disabled
                && overlaps(addr, size, bus->regions[i]->base, bus->regions[i]->size))
                return RES_SPLIT;
        h->watched = bus->n_watches && watched(bus, addr, size);
        return RES_NONE;
    }
    if (end - w->base >= w->size || end < addr || shadowed(bus, idx, addr, size))
        return RES_SPLIT;

    uint64_t origin = w->base;
    uam_region *r = w;
    if (w->kind == UAM_REGION_ALIAS) {
        origin = w->base - w->target_off;
        r = w->target;
    }
    h->r = r;
    h->off = addr - origin;
    h->watched = bus->n_watches && watched(bus, addr, size);

    /* A page that still has to fill itself is never cached: its first access must come
     * through here, where the caller fills it. */
    if (r->lazy && lazy_page(r, h->off >> UAM_PAGE_SHIFT))
        return RES_ONE;

    /* Cache the page only if this region owns all of it and no watch is there. */
    if (page >= w->base && page + UAM_PAGE_SIZE - 1 <= w->base + w->size - 1
        && !shadowed(bus, idx, page, UAM_PAGE_SIZE)
        && !(bus->n_watches && watched(bus, page, UAM_PAGE_SIZE))) {
        bus->tlb[slot].page = page;
        bus->tlb[slot].r = r;
        bus->tlb[slot].origin = origin;
    } else if (!h->watched) {
        /* Else cache the part of the page the region covers, if it is all the
         * region's: no higher-priority region and no watch anywhere in it. */
        uint64_t lo = w->base > page ? w->base : page;
        uint64_t hi = w->base + w->size - 1 < page + UAM_PAGE_SIZE - 1 ? w->base + w->size - 1
                                                                      : page + UAM_PAGE_SIZE - 1;
        if (!shadowed(bus, idx, lo, hi - lo + 1)
            && !(bus->n_watches && watched(bus, lo, hi - lo + 1))) {
            bus->sub[sub].lo = lo;
            bus->sub[sub].hi = hi;
            bus->sub[sub].r = r;
            bus->sub[sub].origin = origin;
        }
    }
    return RES_ONE;
}

UAM_HOT("60_bus")
const uam_region *uam_bus_find(const uam_bus *bus, uint64_t addr)
{
    return winner(bus, addr, NULL);
}

/* ---- value <-> bytes --------------------------------------------------- */

static uint64_t bytes_to_val(const uint8_t *p, unsigned size, bool be)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint64_t)p[be ? size - 1 - i : i] << (8 * i);
    return v;
}

static void val_to_bytes(uint8_t *p, unsigned size, bool be, uint64_t v)
{
    for (unsigned i = 0; i < size; i++)
        p[be ? size - 1 - i : i] = (uint8_t)(v >> (8 * i));
}

static uint64_t bswap_n(uint64_t v, unsigned size)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < size; i++)
        r |= ((v >> (8 * i)) & 0xFF) << (8 * (size - 1 - i));
    return r;
}

static bool valid_size(unsigned size)
{
    return size == 1 || size == 2 || size == 4 || size == 8;
}

/* ---- the access record ------------------------------------------------- */

/*
 * A bus keeps the access it has a device serving: the device and the access's flags, set
 * around the call into the device and restored after it (an access a device makes through
 * the same bus while serving one nests in it). That is all the path to a device pays;
 * the record is worked out only when a device asks (uam_bus_serving).
 */

/* In the flags of an access: a tool made it (uam_bus_tool_*). Above every UAM_ACC_* bit;
 * the bus tests the others only, and a record never shows it. */
#define ACC_TOOL (1u << 31)

/* What a bus was serving before it serves another access (held by the caller). */
typedef struct served {
    const struct uam_device *dev;
    unsigned                 attrs;
} served;

/* The bus serves d an access made with attrs, until serve_end with what this returns. */
static inline served serve(uam_bus *bus, const struct uam_device *d, unsigned attrs)
{
    const served was = { bus->serving, bus->serving_attrs };
    bus->serving = d;
    bus->serving_attrs = attrs;
    return was;
}

static inline void serve_end(uam_bus *bus, served was)
{
    bus->serving = was.dev;
    bus->serving_attrs = was.attrs;
}

/* What the access bus has dev serving says: a processor's names the processor running (the
 * bus's master op) and its state; a tool's and a debugger's name no master. */
const uam_access *uam_bus_serving(uam_bus *bus, const struct uam_device *dev)
{
    if (bus->serving != dev || !dev)
        return NULL;
    const unsigned attrs = bus->serving_attrs & ~ACC_TOOL;
    unsigned state = 0;
    uam_brick *master = NULL;
    if (!(bus->serving_attrs & ACC_TOOL) && !(attrs & UAM_ACC_DEBUG) && bus->master)
        master = bus->master(bus->master_ctx, &state);
    bus->acc = (uam_access){ .master = master, .attrs = (attrs & ~UAM_ACC_STATE) | state };
    return &bus->acc;
}

uam_status uam_bus_tool_read(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs,
                             uint64_t *val)
{
    return uam_bus_read(bus, addr, size, attrs | ACC_TOOL, val);
}

uam_status uam_bus_tool_write(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs,
                              uint64_t val)
{
    return uam_bus_write(bus, addr, size, attrs | ACC_TOOL, val);
}

/* ---- device dispatch (byte order, implemented widths) ------------------ */

static bool dev_is_be(const uam_region *r, const uam_device *d)
{
    unsigned e = (r && r->endian) ? r->endian : uam_device_ops_of(d)->endian;
    return e & UAM_ACC_BE;
}

/* Size of the device register units an access of `size` is served with. */
static unsigned unit_size(const uam_device_ops *o, unsigned size)
{
    unsigned mn = o->impl_min ? o->impl_min : 1, mx = o->impl_max ? o->impl_max : 8;
    return size < mn ? mn : size > mx ? mx : size;
}

/* A device read through `rd`: the device's read handler, or its peek handler
 * for a debugger. */
typedef uam_status (*dev_reader)(uam_device *dev, uint64_t off, unsigned size, uint64_t *val);

static uam_status dev_read_with(const uam_region *r, uam_device *d, dev_reader rd, uint64_t off,
                                unsigned size, bool acc_be, uint64_t *val)
{
    const uam_device_ops *o = uam_device_ops_of(d);
    const bool dbe = dev_is_be(r, d);
    const unsigned u = unit_size(o, size);

    if (u == size && (!o->impl_min || (off & (o->impl_min - 1)) == 0)) {
        uint64_t v = 0;
        uam_status st = rd(d, off, size, &v);
        if (st != UAM_OK)
            return st;
        v &= uam_mask(size * 8);
        *val = acc_be != dbe ? bswap_n(v, size) : v;
        return UAM_OK;
    }

    /* Serve through the device's register units, byte lane by byte lane. */
    uint8_t bytes[8];
    for (uint64_t ub = off & ~(uint64_t)(u - 1); ub < off + size; ub += u) {
        uint64_t uv = 0;
        uam_status st = rd(d, ub, u, &uv);
        if (st != UAM_OK)
            return st;
        for (unsigned k = 0; k < u; k++) {
            uint64_t pos = ub + k;
            if (pos >= off && pos < off + size)
                bytes[pos - off] = (uint8_t)(uv >> (8 * (dbe ? u - 1 - k : k)));
        }
    }
    *val = bytes_to_val(bytes, size, acc_be);
    return UAM_OK;
}

/* A debugger's read of a device, through its peek op, with the access's record. */
static inline uam_status dev_peek(uam_bus *bus, unsigned attrs, const uam_region *r, uam_device *d,
                           uint64_t off, unsigned size, bool acc_be, uint64_t *val)
{
    const served was = serve(bus, d, attrs);
    uam_status st = dev_read_with(r, d, uam_device_ops_of(d)->peek, off, size, acc_be, val);
    serve_end(bus, was);
    return st;
}

uam_status uam_bus_region_peek(uam_bus *bus, const uam_region *r, uint64_t off, unsigned size,
                               uint64_t *val)
{
    if (!r || !r->dev || !(r->kind == UAM_REGION_MMIO || (r->kind == UAM_REGION_ROMD && !r->rom_mode))
        || !uam_device_ops_of(r->dev)->peek || !valid_size(size) || off >= r->size
        || size > r->size - off)
        return UAM_ERR_FAULT;
    const bool be = dev_is_be(r, r->dev);
    return dev_peek(bus, UAM_ACC_DEBUG | (be ? UAM_ACC_BE : UAM_ACC_LE), r, r->dev, off, size, be,
                    val);
}

/* A device's read and write, for a master's access, with the access's record: a device
 * with a `sync` op is first brought up to the time of the access. (A debugger's peek
 * changes nothing and is not.) Inline, as the path to a device is a call shorter so. */
static inline uam_status dev_read(uam_bus *bus, unsigned attrs, const uam_region *r, uam_device *d,
                           uint64_t off, unsigned size, bool acc_be, uint64_t *val)
{
    const uam_device_ops *o = uam_device_ops_of(d);
    const served was = serve(bus, d, attrs);
    if (o->sync)
        o->sync(d, uam_device_now(d));
    uam_status st = dev_read_with(r, d, o->read, off, size, acc_be, val);
    serve_end(bus, was);
    return st;
}

static uam_status dev_write_units(const uam_region *r, uam_device *d, uint64_t off,
                                  unsigned size, bool acc_be, uint64_t val);

static inline uam_status dev_write(uam_bus *bus, unsigned attrs, const uam_region *r, uam_device *d,
                            uint64_t off, unsigned size, bool acc_be, uint64_t val)
{
    const uam_device_ops *o = uam_device_ops_of(d);
    const served was = serve(bus, d, attrs);
    if (o->sync)
        o->sync(d, uam_device_now(d));
    uam_status st = dev_write_units(r, d, off, size, acc_be, val);
    serve_end(bus, was);
    return st;
}

static uam_status dev_write_units(const uam_region *r, uam_device *d, uint64_t off,
                                  unsigned size, bool acc_be, uint64_t val)
{
    const uam_device_ops *o = uam_device_ops_of(d);
    const bool dbe = dev_is_be(r, d);
    const unsigned u = unit_size(o, size);

    if (u == size && (!o->impl_min || (off & (o->impl_min - 1)) == 0))
        return o->write(d, off, size, acc_be != dbe ? bswap_n(val, size) : val);

    uint8_t bytes[8];
    val_to_bytes(bytes, size, acc_be, val);
    for (uint64_t ub = off & ~(uint64_t)(u - 1); ub < off + size; ub += u) {
        uint64_t uv = 0, mask = 0;
        bool full = ub >= off && ub + u <= off + size;
        if (!full && !o->write_masked) {
            /* Read-merge-write for devices without byte enables. */
            uam_status st = o->read(d, ub, u, &uv);
            if (st != UAM_OK)
                return st;
        }
        for (unsigned k = 0; k < u; k++) {
            uint64_t pos = ub + k;
            if (pos < off || pos >= off + size)
                continue;
            unsigned sh = 8 * (dbe ? u - 1 - k : k);
            uv = (uv & ~(UINT64_C(0xFF) << sh)) | ((uint64_t)bytes[pos - off] << sh);
            mask |= UINT64_C(0xFF) << sh;
        }
        uam_status st = (!full && o->write_masked) ? o->write_masked(d, ub, u, uv, mask)
                                                   : o->write(d, ub, u, uv);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}

/* The calls dev_read_with and dev_write_units make for an access of `size` bytes (bus.h,
 * uam_bus_dev_calls): the same units, over every offset modulo 8 (a unit and the alignment
 * impl_min asks are at most 8 bytes, so the pattern repeats). */
unsigned uam_bus_dev_calls(const uam_device_ops *o, unsigned size, unsigned kind)
{
    const unsigned u = unit_size(o, size);
    unsigned most = 0;
    for (uint64_t off = 0; off < 8; off++) {
        unsigned r = 0, w = 0;
        if (u == size && (!o->impl_min || (off & (o->impl_min - 1)) == 0)) {
            r = w = 1;
        } else {
            for (uint64_t ub = off & ~(uint64_t)(u - 1); ub < off + size; ub += u) {
                const bool full = ub >= off && ub + u <= off + size;
                r++;
                w += !full && !o->write_masked ? 2 : 1;   /* read-merge-write */
            }
        }
        const unsigned n = kind == UAM_BUS_CALLS_READ ? r : kind == UAM_BUS_CALLS_WRITE ? w : r + w;
        if (n > most)
            most = n;
    }
    return most;
}

/* ---- accesses ---------------------------------------------------------- */

/* The 64-byte lines of one page that [off, off+len) touches (within the page). */
static uint64_t line_mask(uint64_t off, uint64_t len)
{
    unsigned first = (unsigned)(off & (UAM_PAGE_SIZE - 1)) >> 6;
    unsigned last = (unsigned)((off + len - 1) & (UAM_PAGE_SIZE - 1)) >> 6;
    uint64_t hi = last == 63 ? ~0ull : (1ull << (last + 1)) - 1;
    return hi & ~((1ull << first) - 1);
}

/* Bytes [off, off+len) of r's backing store changed. A page with translated
 * code loses it (new generation, hook) when a written line holds code. */
UAM_HOT("60_bus")
static void note_write(uam_bus *bus, uam_region *r, uint64_t off, uint64_t len)
{
    /* The region's copies of the store's arrays: the store itself only when code changes. */
    while (len) {
        uint64_t pidx = off >> UAM_PAGE_SHIFT;
        uint64_t room = UAM_PAGE_SIZE - (off & (UAM_PAGE_SIZE - 1));
        uint64_t n = room < len ? room : len;
        if (!r->code_page[pidx]) {
            r->page_gen[pidx] = ++*bus->seq;
        } else if (r->code_lines[pidx] & line_mask(off, n)) {
            uam_store *s = r->store;
            r->page_gen[pidx] = ++*bus->seq;
            r->code_page[pidx] = 0;
            r->code_lines[pidx] = 0;
            s->n_code_pages--;
            store_sync(s);
            /* Every bus the store is mapped in: its executors may run that code. */
            for (uint32_t i = 0; i < s->n_maps; i++) {
                s->maps[i].bus->code_gen++;
                code_changed(s->maps[i].bus, (s->maps[i].r->base + off) & UAM_PAGE_MASK);
            }
        }
        off += n;
        len -= n;
    }
}

static void note_code_change(uam_bus *bus, uam_region *r, uint64_t off)
{
    note_write(bus, r, off & UAM_PAGE_MASK, UAM_PAGE_SIZE);
}

/* Mark the pages of r's backing store in [off, off+len) dirty (len > 0). */
UAM_HOT("60_bus")
static void mark_dirty(uam_region *r, uint64_t off, uint64_t len)
{
    for (uint64_t p = off >> UAM_PAGE_SHIFT; p <= (off + len - 1) >> UAM_PAGE_SHIFT; p++) {
        r->dirty[p >> 6] |= UINT64_C(1) << (p & 63);
        if (r->lazy)
            r->lazy[p >> 6] &= ~(UINT64_C(1) << (p & 63));   /* written: nothing left to fill */
    }
}

/* Fill a waiting page, telling the observer first (`acc`: the offset of the access). */
static void lazy_fill(uam_bus *bus, uam_region *r, uint64_t p, uint64_t acc, bool write)
{
    const uint64_t off = p << UAM_PAGE_SHIFT;
    const uint64_t n = r->size - off < UAM_PAGE_SIZE ? r->size - off : UAM_PAGE_SIZE;
    const uam_bus *arm = r->store->lazy_bus ? r->store->lazy_bus : bus;   /* who armed it */
    if (arm->lazy_obs)
        arm->lazy_obs(arm->lazy_ctx, r, acc, write);
    for (uint64_t i = 0; i < n; i++)
        r->host[off + i] = arm->lazy_pat[i & 3];
    note_write(bus, r, off, n);
    mark_dirty(r, off, n);   /* the restore takes it back; the wait is over */
}

/* An access to [off, off+len) of r: fill the pages of it that are still waiting. */
static inline void lazy_touch(uam_bus *bus, uam_region *r, uint64_t off, uint64_t len, bool write)
{
    if (!r->lazy || !len)
        return;
    for (uint64_t p = off >> UAM_PAGE_SHIFT; p <= (off + len - 1) >> UAM_PAGE_SHIFT; p++)
        if (lazy_page(r, p))
            lazy_fill(bus, r, p, off > (p << UAM_PAGE_SHIFT) ? off : p << UAM_PAGE_SHIFT, write);
}

static uam_status read_bytewise(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs,
                                uint64_t *val)
{
    uint8_t bytes[8];
    for (unsigned i = 0; i < size; i++) {
        uint64_t b;
        uam_status st = uam_bus_read(bus, addr + i, 1, attrs & ~UAM_ACC_ALIGNED, &b);
        if (st != UAM_OK)
            return st;
        bytes[i] = (uint8_t)b;
    }
    *val = bytes_to_val(bytes, size, attrs & UAM_ACC_BE);
    return UAM_OK;
}

/* A device access, to every device observer (callers test bus->dev_obs.live first). */
static void dev_observe(uam_bus *bus, const uam_region *r, uint64_t addr, unsigned size,
                        bool write, uint64_t val, uam_status st)
{
    uam_subs *s = &bus->dev_obs;
    const uint32_t n = uam_subs_begin(s);
    uam_sub e;
    for (uint32_t i = 0; i < n; i++)
        if (uam_subs_at(s, i, &e))
            ((uam_dev_access_fn)e.fn)(e.ctx, r, addr, size, write, val, st);
    uam_subs_end(s);
}

/* After a guest read a device served: tell the observers. */
static void dev_read_done(uam_bus *bus, const uam_region *r, uint64_t addr, unsigned size,
                          uam_status st, const uint64_t *val)
{
    if (bus->dev_obs.live)
        dev_observe(bus, r, addr, size, false, st == UAM_OK ? *val : 0, st);
}

int uam_bus_add_dev_observer(uam_bus *bus, uam_dev_access_fn fn, void *ctx)
{
    return fn ? uam_subs_add(&bus->dev_obs, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_bus_remove_dev_observer(uam_bus *bus, int id)
{
    uam_subs_remove(&bus->dev_obs, id);
}

/* A device's read or write op said the access is not its own (UAM_ERR_UNCLAIMED, the
 * region is not there for this master): serve it as one no region decodes. Out of line,
 * off the hot path (write_unclaimed below). */
static __attribute__((noinline, cold)) uam_status read_unclaimed(uam_bus *bus, uint64_t addr,
                                                                 unsigned size, unsigned attrs,
                                                                 bool be, uint64_t *val)
{
    if (!bus->unmapped)
        return UAM_ERR_FAULT;
    const uam_status st = dev_read(bus, attrs, NULL, bus->unmapped, addr, size, be, val);
    dev_read_done(bus, NULL, addr, size, st, val);
    return st;
}

UAM_HOT("60_bus")
uam_status uam_bus_read(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs, uint64_t *val)
{
    if (!valid_size(size))
        return UAM_ERR_INVALID;
    if ((attrs & UAM_ACC_ALIGNED) && (addr & (size - 1)))
        return UAM_ERR_MISALIGNED;
    const bool be = attrs & UAM_ACC_BE;
    const bool side_effect_free = attrs & (UAM_ACC_FETCH | UAM_ACC_DEBUG);
    hit h;
    uam_status st;

    if (!side_effect_free && bus->n_watches && guard_hit(bus, addr, size, false, 0))
        return UAM_ERR_FAULT;   /* UAM_WATCH_FAULT guard */

    switch (resolve(bus, addr, size, &h)) {
    case RES_SPLIT:
        return read_bytewise(bus, addr, size, attrs, val);
    case RES_NONE:
        if (!bus->unmapped || side_effect_free)
            return UAM_ERR_FAULT;
        st = dev_read(bus, attrs, NULL, bus->unmapped, addr, size, be, val);
        dev_read_done(bus, NULL, addr, size, st, val);
        break;
    case RES_ONE:
    default:
        switch (h.r->kind) {
        case UAM_REGION_ROMD:
            if (!h.r->rom_mode && !(attrs & UAM_ACC_DEBUG)) {
                if (attrs & UAM_ACC_FETCH)
                    return UAM_ERR_FAULT;  /* no execution from device mode */
                st = dev_read(bus, attrs, h.r, h.r->dev, h.off, size, be, val);
                if (__builtin_expect(st == UAM_ERR_UNCLAIMED, 0))
                    st = read_unclaimed(bus, addr, size, attrs, be, val);
                else
                    dev_read_done(bus, h.r, addr, size, st, val);
                break;
            }
            /* ROM mode reads the backing store */
            __attribute__((fallthrough));
        case UAM_REGION_RAM:
        case UAM_REGION_ROM:
            lazy_touch(bus, h.r, h.off, size, false);
            *val = bytes_to_val(h.r->host + h.off, size, be);
            st = UAM_OK;
            break;
        case UAM_REGION_MMIO:
            /* No execution from devices; a debugger reads only what a device
             * can serve without side effects (its peek handler). */
            if ((attrs & UAM_ACC_FETCH) || (side_effect_free && !uam_device_ops_of(h.r->dev)->peek))
                return UAM_ERR_FAULT;
            if (side_effect_free) {
                st = dev_peek(bus, attrs, h.r, h.r->dev, h.off, size, be, val);
                if (st == UAM_ERR_UNCLAIMED)
                    st = UAM_ERR_FAULT;
            } else {
                st = dev_read(bus, attrs, h.r, h.r->dev, h.off, size, be, val);
                if (__builtin_expect(st == UAM_ERR_UNCLAIMED, 0))
                    st = read_unclaimed(bus, addr, size, attrs, be, val);
                else
                    dev_read_done(bus, h.r, addr, size, st, val);
            }
            break;
        default:
            return UAM_ERR_FAULT;
        }
        break;
    }
    if (st == UAM_OK && h.watched && !side_effect_free)
        fire_watches(bus, addr, size, false, *val);
    return st;
}

uint64_t uam_bus_fault_part(uam_bus *bus, uint64_t addr, unsigned size, bool write)
{
    hit h;
    if (!valid_size(size) || size < 2 || resolve(bus, addr, size, &h) != RES_SPLIT)
        return addr;
    for (unsigned i = 0; i < size; i++)
        switch (resolve(bus, addr + i, 1, &h)) {
        case RES_NONE:
            if (!bus->unmapped)
                return addr + i;
            break;
        case RES_ONE:
            if (write && h.r->kind == UAM_REGION_ROM)
                return addr + i;
            break;
        default:
            break;
        }
    return addr;
}

static uam_status write_bytewise(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs,
                                 uint64_t val)
{
    uint8_t bytes[8];
    val_to_bytes(bytes, size, attrs & UAM_ACC_BE, val);
    for (unsigned i = 0; i < size; i++) {
        uam_status st = uam_bus_write(bus, addr + i, 1, attrs & ~UAM_ACC_ALIGNED, bytes[i]);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}

/* What the machine has sent its devices, for the uninitialised-read check (bus.h): every
 * device write folded in order, so two runs that program the hardware alike agree. */
static inline void digest_dev_write(uam_bus *bus, uint64_t addr, unsigned size, uint64_t val)
{
    if (!bus->digest_on)
        return;
    uint64_t d = bus->dev_digest ^ addr;
    d = (d ^ (d >> 29)) * UINT64_C(0xbf58476d1ce4e5b9);
    d ^= size + (val << 4);
    d = (d ^ (d >> 32)) * UINT64_C(0x94d049bb133111eb);
    bus->dev_digest = d ^ (d >> 29);
}

static __attribute__((noinline, cold)) uam_status write_unclaimed(uam_bus *bus, uint64_t addr,
                                                                  unsigned size, unsigned attrs,
                                                                  bool be, uint64_t val)
{
    if (!bus->unmapped)
        return UAM_ERR_FAULT;
    const uam_status st = dev_write(bus, attrs, NULL, bus->unmapped, addr, size, be, val);
    digest_dev_write(bus, addr, size, val);
    if (bus->dev_obs.live)
        dev_observe(bus, NULL, addr, size, true, val, st);
    return st;
}

UAM_HOT("60_bus")
uam_status uam_bus_write(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs, uint64_t val)
{
    if (!valid_size(size))
        return UAM_ERR_INVALID;
    if ((attrs & UAM_ACC_ALIGNED) && (addr & (size - 1)))
        return UAM_ERR_MISALIGNED;
    const bool be = attrs & UAM_ACC_BE;
    const bool debug = attrs & UAM_ACC_DEBUG;
    val &= uam_mask(size * 8);
    hit h;
    uam_status st;

    if (!debug && bus->n_watches && guard_hit(bus, addr, size, true, val))
        return UAM_ERR_FAULT;   /* UAM_WATCH_FAULT guard */

    switch (resolve(bus, addr, size, &h)) {
    case RES_SPLIT:
        return write_bytewise(bus, addr, size, attrs, val);
    case RES_NONE:
        if (!bus->unmapped || debug)
            return UAM_ERR_FAULT;
        st = dev_write(bus, attrs, NULL, bus->unmapped, addr, size, be, val);
        digest_dev_write(bus, addr, size, val);
        if (bus->dev_obs.live)
            dev_observe(bus, NULL, addr, size, true, val, st);
        break;
    case RES_ONE:
    default:
        switch (h.r->kind) {
        case UAM_REGION_ROM:
            return UAM_ERR_FAULT;
        case UAM_REGION_ROMD:
            if (!debug) {
                st = dev_write(bus, attrs, h.r, h.r->dev, h.off, size, be, val);
                if (__builtin_expect(st == UAM_ERR_UNCLAIMED, 0)) {
                    st = write_unclaimed(bus, addr, size, attrs, be, val);
                    break;
                }
                digest_dev_write(bus, addr, size, val);
                if (bus->dev_obs.live)
                    dev_observe(bus, h.r, addr, size, true, val, st);
                break;
            }
            /* a debugger pokes the backing store */
            __attribute__((fallthrough));
        case UAM_REGION_RAM:
            lazy_touch(bus, h.r, h.off, size, true);
            val_to_bytes(h.r->host + h.off, size, be, val);
            mark_dirty(h.r, h.off, size);
            if (h.r->n_code_pages)
                note_write(bus, h.r, h.off, size);
            st = UAM_OK;
            break;
        case UAM_REGION_MMIO:
            if (debug)
                return UAM_ERR_FAULT;
            st = dev_write(bus, attrs, h.r, h.r->dev, h.off, size, be, val);
            if (__builtin_expect(st == UAM_ERR_UNCLAIMED, 0)) {
                st = write_unclaimed(bus, addr, size, attrs, be, val);
                break;
            }
            digest_dev_write(bus, addr, size, val);
            if (bus->dev_obs.live)
                dev_observe(bus, h.r, addr, size, true, val, st);
            break;
        default:
            return UAM_ERR_FAULT;
        }
        break;
    }
    if (st == UAM_OK && h.watched && !debug)
        fire_watches(bus, addr, size, true, val);
    return st;
}

uam_status uam_bus_load_bytes(uam_bus *bus, uint64_t addr, const void *data, size_t len)
{
    const uint8_t *src = data;
    while (len) {
        hit h;
        if (resolve(bus, addr, 1, &h) != RES_ONE || !has_backing(h.r)) {
            uam_log(UAM_LOG_ERROR, "bus", "cannot load image bytes at 0x%llx: no RAM/ROM there",
                    (unsigned long long)addr);
            return UAM_ERR_FAULT;
        }
        /* Stay within this page: the next one may belong to another region. */
        uint64_t room = UAM_PAGE_SIZE - (addr & (UAM_PAGE_SIZE - 1));
        if (room > h.r->size - h.off)
            room = h.r->size - h.off;
        size_t n = (size_t)room < len ? (size_t)room : len;
        lazy_touch(bus, h.r, h.off, n, true);
        memcpy(h.r->host + h.off, src, n);
        note_write(bus, h.r, h.off, n);
        mark_dirty(h.r, h.off, n);
        addr += n;
        src += n;
        len -= n;
    }
    return UAM_OK;
}

/* ---- DMA --------------------------------------------------------------- */

/* Resolve one DMA chunk: at most the rest of addr's page within one backed region. */
static uam_status dma_chunk(uam_bus *bus, uint64_t addr, size_t len, bool write, hit *h, size_t *n)
{
    if (resolve(bus, addr, 1, h) != RES_ONE)
        return UAM_ERR_FAULT;
    bool ok = write ? h->r->kind == UAM_REGION_RAM
                    : h->r->kind == UAM_REGION_RAM || h->r->kind == UAM_REGION_ROM
                          || (h->r->kind == UAM_REGION_ROMD && h->r->rom_mode);
    if (!ok)
        return UAM_ERR_FAULT;
    uint64_t room = UAM_PAGE_SIZE - (addr & (UAM_PAGE_SIZE - 1));
    if (room > h->r->size - h->off)
        room = h->r->size - h->off;
    *n = (size_t)room < len ? (size_t)room : len;
    return UAM_OK;
}

static uam_status dma_read(uam_bus *bus, uint64_t addr, uint8_t *dst, size_t len,
                           const uam_region **first)
{
    while (len) {
        hit h;
        size_t n;
        uam_status st = dma_chunk(bus, addr, len, false, &h, &n);
        if (st != UAM_OK)
            return st;
        if (!*first)
            *first = h.r;
        lazy_touch(bus, h.r, h.off, n, false);
        memcpy(dst, h.r->host + h.off, n);
        addr += n;
        dst += n;
        len -= n;
    }
    return UAM_OK;
}

static uam_status dma_write(uam_bus *bus, uint64_t addr, const uint8_t *src, size_t len,
                            const uam_region **first)
{
    while (len) {
        hit h;
        size_t n;
        uam_status st = dma_chunk(bus, addr, len, true, &h, &n);
        if (st != UAM_OK)
            return st;
        if (!*first)
            *first = h.r;
        lazy_touch(bus, h.r, h.off, n, true);
        memcpy(h.r->host + h.off, src, n);
        note_write(bus, h.r, h.off, n);
        mark_dirty(h.r, h.off, n);
        addr += n;
        src += n;
        len -= n;
    }
    return UAM_OK;
}

/* A DMA transfer by `master` (NULL: a tool), to every DMA observer (callers test
 * bus->dma_obs.live first), with the transfer's record. */
static void dma_observe(uam_bus *bus, uam_device *master, const uam_region *first,
                        uint64_t addr, size_t len, bool write, uam_status st)
{
    const uam_access acc = { .master = master ? &master->brick : NULL,
                             .attrs = master ? uam_device_access_bits(master) : 0 };
    uam_subs *s = &bus->dma_obs;
    const uint32_t n = uam_subs_begin(s);
    uam_sub e;
    for (uint32_t i = 0; i < n; i++)
        if (uam_subs_at(s, i, &e))
            ((uam_dma_access_fn)e.fn)(e.ctx, &acc, first, addr, len, write, st);
    uam_subs_end(s);
}

uam_status uam_bus_dma_read(uam_bus *bus, uam_device *master, uint64_t addr, void *buf,
                            size_t len)
{
    const uam_region *first = NULL;
    uam_status st = dma_read(bus, addr, buf, len, &first);
    if (bus->dma_obs.live)
        dma_observe(bus, master, first, addr, len, false, st);
    return st;
}

uam_status uam_bus_peek_bytes(uam_bus *bus, uint64_t addr, void *buf, size_t len)
{
    const uam_region *first = NULL;
    return dma_read(bus, addr, buf, len, &first);
}

uam_status uam_bus_dma_write(uam_bus *bus, uam_device *master, uint64_t addr, const void *buf,
                             size_t len)
{
    const uam_region *first = NULL;
    uam_status st = dma_write(bus, addr, buf, len, &first);
    if (bus->dma_obs.live)
        dma_observe(bus, master, first, addr, len, true, st);
    return st;
}

int uam_bus_add_dma_observer(uam_bus *bus, uam_dma_access_fn fn, void *ctx)
{
    return fn ? uam_subs_add(&bus->dma_obs, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_bus_remove_dma_observer(uam_bus *bus, int id)
{
    uam_subs_remove(&bus->dma_obs, id);
}

/* ---- run-time decode changes ------------------------------------------ */

/* The enabled region other than r at r's priority that [base, base+size) would overlap. */
static const uam_region *same_prio_overlap(const uam_bus *bus, const uam_region *r, uint64_t base)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        const uam_region *o = bus->regions[i];
        if (o != r && o->prio == r->prio && !o->disabled && overlaps(base, r->size, o->base, o->size))
            return o;
    }
    return NULL;
}

/* Refuse a decode change that overlaps o, as mapping there is refused. */
static uam_status refuse_overlap(const uam_region *r, const uam_region *o)
{
    uam_log(UAM_LOG_ERROR, "bus", "region %s overlaps %s at the same priority (%d)", r->name,
            o->name, o->prio);
    return UAM_ERR_INVALID;
}

/* Region r changed its place or enable bit: after the places are sealed, r is marked and
 * counted (once); before, where it ends up is its sealed place. */
static void note_change(uam_bus *bus, uam_region *r)
{
    if (bus->places_sealed && r->seal_idx != UINT32_MAX && !r->moved) {
        r->moved = true;
        bus->n_moved++;
    }
}

uam_status uam_bus_region_enable(uam_bus *bus, uam_region *r, bool on)
{
    if (r->disabled == !on)
        return UAM_OK;
    const uam_region *o = on ? same_prio_overlap(bus, r, r->base) : NULL;
    if (o)
        return refuse_overlap(r, o);
    r->disabled = !on;
    note_change(bus, r);
    regions_changed(bus, r->base & UAM_PAGE_MASK);
    return UAM_OK;
}

uam_status uam_bus_region_move(uam_bus *bus, uam_region *r, uint64_t base)
{
    if (r->base == base)
        return UAM_OK;
    if (base + r->size - 1 < base)
        return UAM_ERR_INVALID;
    const uam_region *o = !r->disabled ? same_prio_overlap(bus, r, base) : NULL;
    if (o)
        return refuse_overlap(r, o);
    r->base = base;
    note_change(bus, r);
    regions_changed(bus, base & UAM_PAGE_MASK);
    return UAM_OK;
}

uint32_t uam_bus_seal_places(uam_bus *bus, uint64_t *bases, uint32_t first)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        bases[first + i] = r->base;
        r->seal_idx = first + i;
        r->seal_disabled = r->disabled;
        r->moved = false;
    }
    bus->n_moved = 0;
    bus->places_sealed = true;
    return bus->n_regions;
}

void uam_bus_unmap_mmio(uam_bus *bus, uam_region *r)
{
    if (!r || r->kind != UAM_REGION_MMIO)
        return;
    for (uint32_t i = 0; i < bus->n_regions; i++)
        if (bus->regions[i]->kind == UAM_REGION_ALIAS && bus->regions[i]->target == r)
            return;
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        if (bus->regions[i] != r)
            continue;
        memmove(&bus->regions[i], &bus->regions[i + 1],
                sizeof(*bus->regions) * (bus->n_regions - i - 1));
        bus->n_regions--;
        bus->n_moved -= r->moved;
        regions_changed(bus, r->base & UAM_PAGE_MASK);
        region_free(r);
        return;
    }
}

/* ---- ROMD -------------------------------------------------------------- */

/* Bytes [off, off+len) of r's backing store were replaced from outside the guest: like a
 * guest store, a page loses its translated code only when a written line holds code
 * (data sharing a page with code, restored by a snapshot, keeps the code translated). */
static void drop_code_pages(uam_bus *bus, uam_region *r, uint64_t off, uint64_t len)
{
    if (len)
        note_write(bus, r, off, len);
}

void uam_bus_romd_set_mode(uam_bus *bus, uam_region *r, bool rom)
{
    if (r->kind != UAM_REGION_ROMD || r->rom_mode == rom)
        return;
    r->rom_mode = rom;
    bus->direct_gen++;
    bus->code_gen++;
    /* Code fetched in ROM mode is no longer what a fetch would see. */
    if (!rom && r->n_code_pages) {
        uint64_t npages = (r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT;
        for (uint64_t p = 0; p < npages && r->n_code_pages; p++)
            if (r->code_page[p])
                note_code_change(bus, r, p << UAM_PAGE_SHIFT);
    }
}

uint8_t *uam_bus_romd_backing(uam_region *r)
{
    return r->kind == UAM_REGION_ROMD ? r->host : NULL;
}

void uam_bus_romd_dirty(uam_bus *bus, uam_region *r, uint64_t off, uint64_t len)
{
    if (r->kind != UAM_REGION_ROMD || off >= r->size)
        return;
    if (len > r->size - off)
        len = r->size - off;
    drop_code_pages(bus, r, off, len);
    if (len)
        mark_dirty(r, off, len);
}

/* ---- dirty pages (snapshots) ------------------------------------------- */

/* Every other bus that store s is mapped in tracks writes from here (a write through it to
 * a clean page takes the slow path, which marks it): it drops its cached write access. */
static void store_track(const uam_store *s, const uam_bus *bus)
{
    for (uint32_t i = 0; i < s->n_maps; i++) {
        uam_bus *o = s->maps[i].bus;
        if (o != bus) {
            o->track_dirty = true;
            o->write_gen++;
        }
    }
}

void uam_bus_dirty_reset(uam_bus *bus)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (has_backing(r)) {
            uint64_t npages = (r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT;
            memset(r->dirty, 0, sizeof(uint64_t) * ((npages + 63) / 64));
            if (r->shared)
                store_track(r->store, bus);
        }
    }
    bus->track_dirty = true;
    bus->write_gen++;    /* clean pages must lose their direct write access; reads keep theirs */
}

void uam_bus_dirty_stop(uam_bus *bus)
{
    if (!bus->track_dirty)
        return;
    /* Writes on an executor's fast path are no longer seen: from here every page counts
     * as written. Writers get their direct access back as they refill (uam_bus_page_host
     * no longer withholds clean pages); nothing cached needs to go. */
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (has_backing(r)) {
            uint64_t npages = (r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT;
            memset(r->dirty, 0xFF, sizeof(uint64_t) * ((npages + 63) / 64));
        }
    }
    bus->track_dirty = false;
}

/* ---- written pages and lazily filled pages ----------------------------- */

static uint64_t bitmap_words(const uam_region *r)
{
    return (((r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT) + 63) >> 6;
}

static bool is_ram(const uam_region *r)
{
    return r->kind == UAM_REGION_RAM && r->host;
}

uam_status uam_bus_written_track(uam_bus *bus)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (!is_ram(r) || r->written)
            continue;
        uam_store *s = r->store;
        if (!(s->written = calloc(bitmap_words(r), sizeof(uint64_t))))
            return UAM_ERR_NOMEM;
        store_sync(s);
        if (s->n_maps > 1)
            store_track(s, bus);
    }
    if (!bus->track_dirty) {
        bus->track_dirty = true;
        bus->write_gen++;    /* a clean page must now be reported by its first write */
    }
    return UAM_OK;
}

void uam_bus_written_merge(uam_bus *bus)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (!r->written)
            continue;
        for (uint64_t w = 0; w < bitmap_words(r); w++)
            r->written[w] |= r->dirty[w];
        /* A page whose bytes are not all zero was written by someone, even if it went
         * round the dirty tracking (a board that copies an image into the backing store). */
        const uint64_t pages = (r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT;
        for (uint64_t p = 0; p < pages; p++) {
            if ((r->written[p >> 6] >> (p & 63)) & 1)
                continue;
            const uint64_t off = p << UAM_PAGE_SHIFT;
            const uint64_t n = r->size - off < UAM_PAGE_SIZE ? r->size - off : UAM_PAGE_SIZE;
            const uint8_t *q = r->host + off;
            for (uint64_t k = 0; k < n; k += 8) {
                uint64_t v;
                memcpy(&v, q + k, n - k < 8 ? n - k : 8);
                if (v) {
                    r->written[p >> 6] |= UINT64_C(1) << (p & 63);
                    break;
                }
            }
        }
    }
}

void uam_bus_written_mark(uam_bus *bus, uint64_t addr, uint64_t len)
{
    for (uint32_t i = 0; i < bus->n_regions && len; i++) {
        uam_region *r = bus->regions[i];
        if (!r->written || addr + len <= r->base || addr >= r->base + r->size)
            continue;
        const uint64_t lo = addr > r->base ? addr - r->base : 0;
        const uint64_t hi = addr + len < r->base + r->size ? addr + len - r->base : r->size;
        for (uint64_t p = lo >> UAM_PAGE_SHIFT; p <= (hi - 1) >> UAM_PAGE_SHIFT; p++)
            r->written[p >> 6] |= UINT64_C(1) << (p & 63);
    }
}

/* The other buses bus's stores are mapped in: what they cached of those pages goes. */
static void store_flush_others(uam_bus *bus)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        const uam_store *s = bus->regions[i]->store;
        for (uint32_t k = 0; s && s->n_maps > 1 && k < s->n_maps; k++)
            if (s->maps[k].bus != bus)
                tlb_flush(s->maps[k].bus);
    }
}

uam_status uam_bus_lazy_arm(uam_bus *bus, const uint8_t pat[4], uam_lazy_fn obs, void *ctx)
{
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_region *r = bus->regions[i];
        if (!is_ram(r) || !r->written)
            continue;
        if (!r->lazy) {
            if (!(r->store->lazy = calloc(bitmap_words(r), sizeof(uint64_t))))
                return UAM_ERR_NOMEM;
            store_sync(r->store);
        }
        r->store->lazy_bus = bus;
        const uint64_t pages = (r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT;
        for (uint64_t w = 0; w < bitmap_words(r); w++) {
            uint64_t bits = ~r->written[w];
            if ((w + 1) * 64 > pages)   /* the tail of the last word is no page */
                bits &= pages > w * 64 ? (UINT64_C(1) << (pages - w * 64)) - 1 : 0;
            r->lazy[w] = bits;
        }
    }
    memcpy(bus->lazy_pat, pat, 4);
    bus->lazy_obs = obs;
    bus->lazy_ctx = ctx;
    tlb_flush(bus);   /* nothing cached may let an access to a waiting page by */
    store_flush_others(bus);
    return UAM_OK;
}

void uam_bus_lazy_disarm(uam_bus *bus)
{
    store_flush_others(bus);
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        uam_store *s = bus->regions[i]->store;
        if (!s || !s->lazy)
            continue;
        free(s->lazy);
        s->lazy = NULL;
        s->lazy_bus = NULL;
        store_sync(s);
    }
    bus->lazy_obs = NULL;
    bus->lazy_ctx = NULL;
    tlb_flush(bus);
}

void uam_bus_mark_dirty(uam_bus *bus, uint64_t addr, uint64_t len)
{
    while (len) {
        hit h;
        uint64_t room = UAM_PAGE_SIZE - (addr & (UAM_PAGE_SIZE - 1));
        uint64_t n = room < len ? room : len;
        if (resolve(bus, addr, 1, &h) == RES_ONE && has_backing(h.r))
            mark_dirty(h.r, h.off, n < h.r->size - h.off ? n : h.r->size - h.off);
        if (n >= len)
            break;
        addr += n;
        len -= n;
    }
}

void uam_bus_region_store(uam_bus *bus, uam_region *r, uint64_t off, const void *src, uint64_t len)
{
    if (!has_backing(r) || off >= r->size || !len)
        return;
    if (len > r->size - off)
        len = r->size - off;
    lazy_touch(bus, r, off, len, true);
    memcpy(r->host + off, src, len);
    drop_code_pages(bus, r, off, len);
    mark_dirty(r, off, len);
}

/* ---- code pages -------------------------------------------------------- */

/* The bytes are marked in whichever regions hold them (several in one bus page: devices,
 * other memory, a region that does not start on a page), each in its own pages. */
void uam_bus_mark_code_range(uam_bus *bus, uint64_t addr, uint64_t len)
{
    while (len) {
        uint64_t room = UAM_PAGE_SIZE - (addr & (UAM_PAGE_SIZE - 1));
        uint64_t n = room < len ? room : len;
        hit h;
        if (resolve(bus, addr, (unsigned)n, &h) != RES_ONE)
            n = segment(bus, addr, n, &h.r, &h.off);
        if (h.r && has_backing(h.r)) {
            uint64_t p = h.off >> UAM_PAGE_SHIFT;
            uam_store *s = h.r->store;
            if (n > UAM_PAGE_SIZE - (h.off & (UAM_PAGE_SIZE - 1)))
                n = UAM_PAGE_SIZE - (h.off & (UAM_PAGE_SIZE - 1));   /* to the region's page end */
            s->code_lines[p] |= line_mask(h.off, n);
            if (!s->code_page[p]) {
                s->code_page[p] = 1;
                s->n_code_pages++;
                store_sync(s);
                /* Writes to this page must now take the slow path, through every bus. */
                for (uint32_t i = 0; i < s->n_maps; i++)
                    s->maps[i].bus->direct_gen++;
            }
        }
        addr += n;
        len -= n;
    }
}

void uam_bus_mark_code(uam_bus *bus, uint64_t addr)
{
    uam_bus_mark_code_range(bus, addr & UAM_PAGE_MASK, UAM_PAGE_SIZE);
}

/* A page of RAM region r that shows two of its pages (from off, not on a page: the region
 * does not start on one): the second must allow the access as page_host asks of the
 * first, and writes are not cached where either holds code (one code-line mask cannot
 * answer for both: stores go the slow way, past the code they may hit). */
static __attribute__((noinline)) bool straddle_ok(const uam_bus *bus, const uam_region *r,
                                                  uint64_t off, bool write)
{
    const uint64_t p = off >> UAM_PAGE_SHIFT;
    if (r->kind != UAM_REGION_RAM)
        return true;
    if (r->lazy && lazy_page(r, p + 1))
        return false;
    return !write || ((!bus->track_dirty || uam_region_page_dirty(r, p + 1))
                      && !r->code_page[p] && !r->code_page[p + 1]);
}

UAM_HOT("60_bus")
static uint8_t *page_host(uam_bus *bus, uint64_t paddr, bool write, const uint64_t **lines)
{
    const uint64_t page = paddr & UAM_PAGE_MASK;
    uint32_t idx = 0;
    const uam_region *w = winner(bus, page, &idx);
    /* The whole page must belong to one region, unshadowed and unwatched. */
    if (!w || page < w->base || page + UAM_PAGE_SIZE - 1 > w->base + w->size - 1
        || shadowed(bus, idx, page, UAM_PAGE_SIZE)
        || (bus->n_watches && watched(bus, page, UAM_PAGE_SIZE)))
        return NULL;
    const uam_region *r = w;
    uint64_t off = page - w->base;
    if (w->kind == UAM_REGION_ALIAS) {
        r = w->target;
        off += w->target_off;
    }
    if (__builtin_expect((off & (UAM_PAGE_SIZE - 1)) != 0, 0) && !straddle_ok(bus, r, off, write))
        return NULL;
    switch (r->kind) {
    case UAM_REGION_RAM:
        if (r->lazy && lazy_page(r, off >> UAM_PAGE_SHIFT))
            return NULL;   /* the first access fills it, on the slow path */
        if (!write)
            break;
        if (bus->track_dirty && !uam_region_page_dirty(r, off >> UAM_PAGE_SHIFT))
            return NULL;
        if (r->code_page[off >> UAM_PAGE_SHIFT]) {
            if (!lines)
                return NULL;
            *lines = &r->code_lines[off >> UAM_PAGE_SHIFT];
        }
        break;
    case UAM_REGION_ROM:
        if (write)
            return NULL;
        break;
    case UAM_REGION_ROMD:
        if (write || !r->rom_mode)
            return NULL;
        break;
    default:
        return NULL;
    }
    return r->host + off;
}

uint8_t *uam_bus_page_host(uam_bus *bus, uint64_t paddr, bool write)
{
    return page_host(bus, paddr, write, NULL);
}

uint8_t *uam_bus_page_host_code(uam_bus *bus, uint64_t paddr, const uint64_t **lines)
{
    *lines = NULL;
    return page_host(bus, paddr, true, lines);
}

/*
 * A page one region holds whole, on a page of its own: that page's generation. Any other
 * page with memory in it (devices or other memory beside it, a region that does not
 * start on a page): the highest of the generations of the region pages it shows and of
 * the map generation, with UAM_PAGE_GEN_SPLIT set. Generations are drawn from one
 * counter and never repeat, so a write to any byte the page shows, or a change of the
 * map, gives a higher one; and the two kinds never meet. A page of devices only: 0.
 */
uint64_t uam_bus_page_gen(uam_bus *bus, uint64_t page)
{
    hit h;
    page &= UAM_PAGE_MASK;
    if (resolve(bus, page, UAM_PAGE_SIZE, &h) == RES_ONE && !(h.off & (UAM_PAGE_SIZE - 1)))
        return has_backing(h.r) ? h.r->page_gen[h.off >> UAM_PAGE_SHIFT] : 0;
    uint64_t g = 0;
    bool mem = false;
    for (uint64_t a = page, left = UAM_PAGE_SIZE; left;) {
        uam_region *r;
        uint64_t off, n = segment(bus, a, left, &r, &off);
        if (r && has_backing(r)) {
            mem = true;
            for (uint64_t p = off >> UAM_PAGE_SHIFT; p <= (off + n - 1) >> UAM_PAGE_SHIFT; p++)
                if (r->page_gen[p] > g)
                    g = r->page_gen[p];
        }
        a += n;
        left -= n;
    }
    if (!mem)
        return 0;
    return UAM_PAGE_GEN_SPLIT | (bus->map_gen > g ? bus->map_gen : g);
}

void uam_bus_dump_map(const uam_bus *bus, FILE *out)
{
    static const char *const kinds[] = { "ram", "rom", "mmio", "romd", "alias" };
    for (uint32_t i = 0; i < bus->n_regions; i++) {
        const uam_region *r = bus->regions[i];
        fprintf(out, "  %016llx-%016llx %-5s prio %5d  %s", (unsigned long long)r->base,
                (unsigned long long)(r->base + r->size - 1), kinds[r->kind], r->prio,
                r->name ? r->name : "?");
        if (r->kind == UAM_REGION_ALIAS)
            fprintf(out, " -> %s+0x%llx", r->target->name ? r->target->name : "?",
                    (unsigned long long)r->target_off);
        if (r->kind == UAM_REGION_ROMD)
            fprintf(out, " (%s mode)", r->rom_mode ? "rom" : "device");
        if (r->disabled)
            fputs(" (disabled)", out);
        fputc('\n', out);
    }
}
