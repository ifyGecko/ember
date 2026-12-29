/*
 * positions.c - The positions of a peripheral bus (uam/positions.h).
 */
#include <stdio.h>

#include "uam/positions.h"

static void end_moved(void *ctx, unsigned k)
{
    const uam_positions *p = ctx;
    p->moved(p->bus, k);
}

bool uam_positions_valid(const char *what, const char *name, unsigned n)
{
    if (n && n <= UAM_POSITIONS_MAX)
        return true;
    uam_log(UAM_LOG_ERROR, "machine", "creating %s \"%s\": %u positions: from 1 to %u", what,
            name ? name : "", n, UAM_POSITIONS_MAX);
    return false;
}

void uam_positions_init(uam_positions *p, uam_device *bus, size_t size, unsigned n,
                        const uam_port_type *type, void (*moved)(uam_device *bus, unsigned k))
{
    *p = (uam_positions){ .n = n, .moved = moved, .bus = bus };
    p->ref = (uam_port_ref *)(void *)((char *)bus + uam_positions_size(size, 0));
    for (unsigned k = 0; k < n; k++) {
        char name[16];
        snprintf(name, sizeof(name), "t%u", k);
        uam_port_need(&bus->brick, name, type, &p->ref[k], 0);
        uam_port_watch_(&bus->brick, name, end_moved, p, k);
    }
}

void uam_positions_save(const uam_positions *p, uam_state_writer *w)
{
    uam_state_put_u32(w, p->n);
    uam_state_put_u64(w, p->sel);
}

void uam_positions_restore(uam_positions *p, uam_state_reader *r)
{
    uam_state_expect_u32(r, p->n, "positions");
    const uint64_t sel = uam_state_get_u64(r);
    if (uam_state_ok(r) && sel & ~uam_positions_all(p)) {
        uam_state_fail(r, "positions 0x%llx selected of %u", (unsigned long long)sel, p->n);
        return;
    }
    p->sel = sel;
}

void uam_positions_describe(const uam_positions *p, void (*line)(void *ctx, const char *text),
                            void *ctx)
{
    for (unsigned k = 0; k < p->n; k++) {
        const uam_port *to = uam_port_peer(uam_brick_port_at(&p->bus->brick, k), 0);
        if (!to)
            continue;
        char t[256], path[160];
        snprintf(t, sizeof(t), "t%u: %s%s%s", k, uam_port_path(to, path, sizeof(path)),
                 uam_port_joined(&p->ref[k]) ? "" : " (empty)",
                 p->sel >> k & 1 ? ", selected" : "");
        line(ctx, t);
    }
}
