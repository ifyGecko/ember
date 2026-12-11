/*
 * regs_int.h - What the register table engine (regs.c) and the tools' side of tables
 * (regs_names.c) share: how an entry's storage is laid out, and the side-effect-free value
 * of one register instance. regs_names.c uses nothing of regs.c, so a program whose
 * devices name no table links no table engine.
 */
#ifndef UAM_REGS_INT_H
#define UAM_REGS_INT_H

#include <string.h>

#include "uam/regs.h"

/* An entry's instances (count 0 or 1: one). */
static inline unsigned regs_count(const uam_reg *r)
{
    return r->count > 1 ? r->count : 1;
}

/* Bytes of an entry's stored integer (a line: its signal). */
static inline unsigned regs_swidth(const uam_reg *r)
{
    if (r->store == UAM_REG_LINE)
        return (unsigned)sizeof(uam_signal);
    return r->swidth ? r->swidth : r->width;
}

/* Bytes between instances' storage. */
static inline size_t regs_sstride(const uam_reg *r)
{
    return r->sstride ? r->sstride : regs_swidth(r);
}

/* The unsigned integer of w bytes (1, 2, 4, 8) at p, host order. */
static inline uint64_t regs_load(const void *p, unsigned w)
{
    switch (w) {
    case 1: { uint8_t v; memcpy(&v, p, 1); return v; }
    case 2: { uint16_t v; memcpy(&v, p, 2); return v; }
    case 4: { uint32_t v; memcpy(&v, p, 4); return v; }
    default: { uint64_t v; memcpy(&v, p, 8); return v; }
    }
}

static inline void regs_store(void *p, unsigned w, uint64_t x)
{
    switch (w) {
    case 1: { uint8_t v = (uint8_t)x; memcpy(p, &v, 1); break; }
    case 2: { uint16_t v = (uint16_t)x; memcpy(p, &v, 2); break; }
    case 4: { uint32_t v = (uint32_t)x; memcpy(p, &v, 4); break; }
    default: memcpy(p, &x, 8); break;
    }
}

/* Does condition c hold on the state at base? (No base: never.) */
static inline bool regs_cond_holds(const void *base, const uam_reg_cond *c)
{
    return base && (regs_load((const char *)base + c->at, c->width) & c->mask) == c->val;
}

/* Where instance i of entry r keeps its value. */
static inline void *regs_storage(const void *base, const uam_reg *r, unsigned i)
{
    return (char *)(uintptr_t)base + r->at + (size_t)i * regs_sstride(r);
}

/* The stored value of instance i of an entry with storage, in the register's bits. */
static inline uint64_t regs_stored(const void *base, const uam_reg *r, unsigned i)
{
    const void *p = regs_storage(base, r, i);
    if (r->store == UAM_REG_LINE)
        return ((const uam_signal *)p)->level != 0;
    return (regs_load(p, regs_swidth(r)) >> r->slsb) & uam_mask(8u * r->width);
}

/*
 * The value of instance i of entry r of the table d shows through view v, read without
 * side effects: its storage, its read callback if the entry is UAM_REG_PURE, its peek
 * callback; for a names-only table the device's own peek op at byte offset `off` (a
 * register its sizes allow, neither a bank's nor a window's). UAM_OK with *val; the
 * status of a callback that failed; UAM_ERR_FAULT when its read has side effects (or the
 * device's peek refused); UAM_ERR_INVALID when it cannot be shown (names-only, not
 * reachable through the device's peek).
 */
uam_status uam_regs_value(const uam_device *d, const uam_reg_view *v, const uam_reg *r,
                          unsigned i, uint64_t off, uint64_t *val);

/*
 * For test_regs.c alone: which path the library's read or write op (uam_regs_read,
 * uam_regs_write) takes for an access of `size` bytes at byte offset `off` as the
 * device's state stands now. ALONE: the inline path (an entry alone at its offset); MORE:
 * the chain and slot path; ENGINE: the general engine, as uam_regs_access always takes.
 * Nothing is accessed.
 */
enum { UAM_REGS_ROUTE_ENGINE, UAM_REGS_ROUTE_ALONE, UAM_REGS_ROUTE_MORE };
int uam_regs_route(const uam_reg_device *rd, uint64_t off, unsigned size, bool write);

#endif /* UAM_REGS_INT_H */
