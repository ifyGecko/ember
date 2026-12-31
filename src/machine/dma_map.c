/*
 * dma_map.c - Addresses of a device, translated through the port "dma-map" (uam/dma_map.h,
 * REDESIGN 26.4): asking for a range whole, and moving it; and a hart's own translation as the
 * one who answers.
 */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "uam/cpu.h"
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

/* ---- a hart's view ------------------------------------------------------------------------ */

typedef struct uam_hart_view {
    uam_hart             *hart;
    unsigned              priv;
    struct uam_hart_view *next;
    char                  name[];
} uam_hart_view;

/* The state the answer depends on is not there (isa.h, view): a line, and the run stops. */
static __attribute__((noinline, cold)) void no_view(const uam_hart_view *v, uint64_t addr)
{
    uam_log(UAM_LOG_ERROR, "machine", "%s:%s: asked for 0x%" PRIx64 " while the hart (%s) is in a state "
            "its translation cannot be told in", v->hart->name, v->name, addr, v->hart->cpu->isa->name);
    uam_machine_stop_at_fault(v->hart->brick.machine, UAM_STOP_ERROR);
}

static bool view_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    const uam_hart_view *v = ctx;
    uam_cpu *cpu = v->hart->cpu;
    uam_xlate xl = { 0 };
    const uam_status st = cpu->isa->view(cpu, ask->addr, ask->write, v->priv, &xl);
    if (__builtin_expect(st != UAM_OK, 0)) {
        out->fault = xl.fault;
        if (st != UAM_ERR_XLATE)
            no_view(v, ask->addr);
        return false;
    }
    const uint64_t size = UINT64_C(1) << (xl.page_shift ? xl.page_shift : UAM_PAGE_SHIFT);
    const uint64_t room = size - (ask->addr & (size - 1));
    out->paddr = xl.paddr;
    out->len = ask->len < room ? ask->len : (uint32_t)room;
    return true;
}

static const uam_port_dma_map_ops view_ops = { .map = view_map };

uam_status uam_hart_offer_dma_map(uam_hart *h, const char *name, unsigned priv)
{
    const uam_isa *isa = h->cpu->isa;
    if (!name || !uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s (%s): offering its translation as \"%s\": no port name",
                h->name, isa->name, name ? name : "");
        return UAM_ERR_INVALID;
    }
    if (uam_world_closed(h->brick.machine->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s (%s): offering %s: the world is %s", h->name, isa->name, name,
                uam_world_sealed(h->brick.machine->world) ? "sealed" : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    if (!isa->view) {
        uam_log(UAM_LOG_ERROR, "machine", "%s (%s): offers no %s: its ISA translates no address", h->name,
                isa->name, name);
        return UAM_ERR_INVALID;
    }
    for (unsigned i = 0; i < uam_brick_nports(&h->brick); i++)
        if (!strcmp(uam_port_name(uam_brick_port_at(&h->brick, i)), name)) {
            uam_log(UAM_LOG_ERROR, "machine", "%s (%s): offering %s: it has a port of that name", h->name,
                    isa->name, name);
            return UAM_ERR_EXISTS;
        }
    uam_hart_view *v = calloc(1, sizeof(*v) + strlen(name) + 1);
    if (!v)
        return UAM_ERR_NOMEM;
    v->hart = h;
    v->priv = priv;
    strcpy(v->name, name);
    v->next = h->views;
    h->views = v;
    uam_port_offer_dma_map(&h->brick, name, &view_ops, v);
    return UAM_OK;
}

void uam_hart_views_fit(uam_hart *h, uam_fit *f)
{
    for (const uam_hart_view *v = h->views; v; v = v->next) {
        const uam_isa *isa = h->cpu->isa;
        const unsigned none = v->priv & ~isa->view_privs(h->cpu);
        if (none)
            uam_fit_refuse(f, &h->brick, NULL, "it offers its translation as %s at privilege 0x%x "
                           "(uam_hart_offer_dma_map), and %s has no 0x%x on this model", v->name, v->priv,
                           isa->name, none);
    }
}

void uam_hart_views_free(uam_hart *h)
{
    for (uam_hart_view *v = h->views, *next; v; v = next) {
        next = v->next;
        free(v);
    }
}
