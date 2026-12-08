/*
 * unknown_mmio.c - Logged fallback for unmapped accesses (uam/dev/unknown_mmio.h).
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/dev/unknown_mmio.h"

#define TABLE_SIZE 4096u   /* distinct addresses tracked; power of two */

typedef struct entry {
    uint64_t addr;
    uint64_t value;
    bool     used;
} entry;

typedef struct unknown_mmio {
    uam_device         dev;
    uam_unknown_policy policy;
    size_t             count;
    uint64_t           untracked;   /* accesses to addresses the table had no room for */
    entry              table[TABLE_SIZE];
} unknown_mmio;

static unknown_mmio *to_um(uam_device *d) { return UAM_CONTAINER_OF(d, unknown_mmio, dev); }

/* Find or create the entry for addr; logs the first access. NULL if full. */
static entry *lookup(unknown_mmio *u, uint64_t addr, bool is_write, unsigned size, uint64_t v)
{
    uint32_t h = (uint32_t)((addr * UINT64_C(0x9E3779B97F4A7C15)) >> 52) & (TABLE_SIZE - 1);
    for (uint32_t probe = 0; probe < TABLE_SIZE; probe++) {
        entry *e = &u->table[(h + probe) & (TABLE_SIZE - 1)];
        if (e->used && e->addr == addr)
            return e;
        if (!e->used) {
            e->used = true;
            e->addr = addr;
            e->value = 0;
            u->count++;
            char at[80], val[32] = "";
            uam_origin_format(at, sizeof(at));   /* the accessing instruction */
            if (is_write)
                snprintf(val, sizeof(val), ": 0x%llx", (unsigned long long)v);
            uam_log(UAM_LOG_WARN, "unknown-mmio", "first %s of %u bytes at 0x%llx%s%s",
                    is_write ? "write" : "read", size, (unsigned long long)addr, val, at);
            return e;
        }
    }
    if (!u->untracked++)
        uam_log(UAM_LOG_WARN, "unknown-mmio", "more than %u distinct unmapped addresses: the "
                "others are not reported, and read 0 even with echo", TABLE_SIZE);
    return NULL;
}

static uam_status um_read(uam_device *d, uint64_t addr, unsigned size, uint64_t *val)
{
    unknown_mmio *u = to_um(d);
    entry *e = lookup(u, addr, false, size, 0);
    *val = (u->policy == UAM_UNKNOWN_POLICY_ECHO && e) ? e->value & uam_mask(size * 8) : 0;
    return UAM_OK;
}

static uam_status um_write(uam_device *d, uint64_t addr, unsigned size, uint64_t v)
{
    unknown_mmio *u = to_um(d);
    entry *e = lookup(u, addr, true, size, v);
    if (e)
        e->value = v;
    return UAM_OK;
}

static void um_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    unknown_mmio *u = to_um(d);
    if (u->count)
        uam_log(UAM_LOG_WARN, "unknown-mmio", "%zu distinct unmapped addresses were accessed%s",
                u->count, u->untracked ? " (and more that were not tracked)" : "");
    free(u);
}

/* The echo policy makes the last value written to each address visible. */
static void um_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    unknown_mmio *u = to_um(d);
    uam_state_put_u32(w, (uint32_t)u->count);
    for (uint32_t i = 0; i < TABLE_SIZE; i++) {
        const entry *e = &u->table[i];
        if (!e->used)
            continue;
        uam_state_put_u32(w, i);
        uam_state_put_u64(w, e->addr);
        uam_state_put_u64(w, e->value);
    }
}

static void um_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    unknown_mmio *u = to_um(d);
    uint32_t n = uam_state_get_u32(r);
    if (n > TABLE_SIZE)
        uam_state_fail(r, "%u addresses saved, the table holds %u", (unsigned)n, TABLE_SIZE);
    if (!uam_state_ok(r))
        return;
    for (uint32_t i = 0; i < TABLE_SIZE; i++)
        u->table[i].used = false;
    u->count = n;
    for (uint32_t k = 0; k < n && uam_state_ok(r); k++) {
        uint32_t i = uam_state_get_u32(r);
        if (i >= TABLE_SIZE) {
            uam_state_fail(r, "table slot %u out of range", (unsigned)i);
            return;
        }
        entry *e = &u->table[i];
        e->used = true;
        e->addr = uam_state_get_u64(r);
        e->value = uam_state_get_u64(r);
    }
}

static const uam_device_ops um_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,unknown-mmio", .save = um_save,
               .restore = um_restore, .destroy = um_destroy },
    .read = um_read,
    .write = um_write,
};

uam_device *uam_unknown_mmio_create(uam_machine *m, const char *name, uam_unknown_policy policy)
{
    unknown_mmio *u = uam_device_new(m, name, sizeof(*u), &um_ops);
    if (!u)
        return NULL;
    u->policy = policy;
    return &u->dev;
}

/* TEMPORARY (stage 3b) */
uam_device *uam_unknown_mmio_create_unplaced(const char *name, uam_unknown_policy policy)
{
    unknown_mmio *u = calloc(1, sizeof(*u));
    if (!u)
        return NULL;
    uam_device_init(&u->dev, &um_ops, name);
    u->policy = policy;
    return &u->dev;
}

size_t uam_unknown_mmio_count(uam_device *d) { return to_um(d)->count; }
