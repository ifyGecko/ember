/*
 * dma_map.c - Addresses of a device, translated through the port "dma-map" (uam/dma_map.h,
 * REDESIGN 26.4): asking for a range whole, and moving it.
 */
#include <inttypes.h>
#include <stdlib.h>

#include "uam/dma_map.h"
#include "uam/machine_core.h"

const uam_port_type uam_port_dma_map = { .name = "dma-map", .flags = UAM_PORT_MANY };

/* The answerer broke its contract: a line with both ends, and the run stops. */
static __attribute__((noinline, cold)) void bad_answer(const uam_port_dma_map_ref *map,
                                                       uam_device *dev, uint64_t addr,
                                                       uint32_t len, uint32_t asked)
{
    char need[200] = "?", offer[200] = "?";
    for (unsigned i = 0; i < uam_brick_nports(&dev->brick); i++) {
        const uam_port *p = uam_brick_port_at(&dev->brick, i);
        if (p->ref != &map->ref)
            continue;
        uam_port_path(p, need, sizeof(need));
        const uam_port *o = uam_port_peer(p, 0);
        if (o)
            uam_brick_path(o->brick, offer, sizeof(offer));
    }
    uam_log(UAM_LOG_ERROR, "machine", "%s: %s answered %" PRIu32 " bytes at 0x%" PRIx64
            ", asked for %" PRIu32, need, offer, len, addr, asked);
    uam_machine_stop_at_fault(dev->brick.machine, UAM_STOP_ERROR);
}

uam_status uam_dma_translate(const uam_port_dma_map_ref *map, uam_device *dev,
                             const uam_dma_ask *what, uint32_t unit, uam_dma_piece *p,
                             unsigned max, unsigned *n, uam_dma_miss *miss)
{
    /* (kept in locals beside the ask: what is stored for a call is not loaded back) */
    uint64_t addr = what->addr, end = 0;
    uint32_t len = what->len;
    uam_dma_ask ask = *what;
    unsigned k = 0;
    *n = 0;
    while (len) {
        uam_dma_answer a = { 0 };
        ask.addr = addr;
        ask.len = len;
        const bool found = uam_port_call_dma_map(map, &ask, &a);
        const uint64_t at = a.paddr, next = addr + a.len;
        const uint32_t got = a.len;
        if (__builtin_expect(!found || got - 1 >= len || ((at ^ addr) & (unit - 1))
                             || (got < len && (next & (unit - 1))), 0)) {
            const bool wrong = found && got - 1 >= len;   /* 0, or more than was asked for */
            const bool divided = found && !wrong && !((at ^ addr) & (unit - 1));
            if (wrong)
                bad_answer(map, dev, addr, got, len);
            if (miss)
                *miss = (uam_dma_miss){ .addr = divided ? next : addr, .fault = found ? 0 : a.fault,
                                        .write = what->write };
            return wrong ? UAM_ERR_INVALID : UAM_ERR_XLATE;
        }
        if (k && at && at == end) {   /* it follows the one before (not over the end) */
            p[k - 1].len += got;
        } else {
            if (k == max)
                return UAM_ERR_NOMEM;
            p[k].paddr = at;
            p[k++].len = got;
        }
        end = at + got;
        addr = next;
        len -= got;
    }
    *n = k;
    return UAM_OK;
}

uam_status uam_dma_move(const uam_port_dma_map_ref *map, uam_space *s, uam_device *dev,
                        const uam_dma_ask *what, void *buf, uam_dma_miss *miss)
{
    if (!map || !uam_port_joined(&map->ref))
        return what->write ? uam_space_dma_write(s, dev, what->addr, buf, what->len)
                           : uam_space_dma_read(s, dev, what->addr, buf, what->len);
    uam_dma_piece few[32], *p = few, *more = NULL;
    size_t max = UAM_ARRAY_LEN(few);
    unsigned n;
    uam_status st;
    /* With no room for the answers they are asked for again: nothing has moved, and asking
     * twice is asking once. */
    while ((st = uam_dma_translate(map, dev, what, 1, p, (unsigned)max, &n, miss)) == UAM_ERR_NOMEM) {
        free(more);
        max *= 8;
        if (max > what->len)
            max = what->len;
        if (!(p = more = malloc(max * sizeof(*p))))
            return UAM_ERR_NOMEM;
    }
    uint8_t *b = buf;
    for (unsigned i = 0; st == UAM_OK && i < n; b += p[i++].len) {
        if (!what->write) {
            st = uam_space_dma_read(s, dev, p[i].paddr, b, p[i].len);
            continue;
        }
        st = uam_space_dma_write(s, dev, p[i].paddr, b, p[i].len);
        uam_space_break_reservations(s, p[i].paddr, p[i].len);
    }
    free(more);
    return st;
}
