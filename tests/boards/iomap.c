/*
 * iomap.c - A table of pages that translates a device's addresses (iomap.h).
 */
#include "uam/device.h"
#include "uam/dma_map.h"
#include "uam/state.h"

#include "iomap.h"

typedef struct page {
    uint64_t page, frame;
    bool     write;
} page;

typedef struct iomap {
    uam_device dev;
    uint32_t   reg[4];                   /* PAGE_HI to FRAME_LO */
    bool       full;
    unsigned   n;
    page       v[TEST_IOMAP_PAGES];      /* in the order put in */
} iomap;

static iomap *iomap_of(uam_device *d) { return UAM_CONTAINER_OF(d, iomap, dev); }

static page *find(iomap *t, uint64_t addr)
{
    const uint64_t at = addr & ~(uint64_t)(TEST_IOMAP_PAGE - 1);
    for (unsigned i = 0; i < t->n; i++)
        if (t->v[i].page == at)
            return &t->v[i];
    return NULL;
}

static bool iomap_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    const page *p = find(ctx, ask->addr);
    if (!p || (ask->write && !p->write)) {
        out->fault = p ? TEST_IOMAP_READ_ONLY : TEST_IOMAP_NONE;
        return false;
    }
    const uint32_t off = (uint32_t)ask->addr & (TEST_IOMAP_PAGE - 1), room = TEST_IOMAP_PAGE - off;
    out->paddr = p->frame + off;
    out->len = ask->len < room ? ask->len : room;
    return true;
}

static const uam_port_dma_map_ops iomap_map_ops = { .map = iomap_map };

bool test_iomap_set(uam_device *dev, uint64_t at, uint64_t frame, unsigned how)
{
    iomap *t = iomap_of(dev);
    page *p = find(t, at);
    uam_machine_note_changed(dev->brick.machine);
    if (how == TEST_IOMAP_OUT) {
        if (p) {
            for (t->n--; p < &t->v[t->n]; p++)
                p[0] = p[1];
        }
        return true;
    }
    if (!p) {
        if (t->n == TEST_IOMAP_PAGES)
            return false;
        p = &t->v[t->n++];
    }
    const uint64_t mask = ~(uint64_t)(TEST_IOMAP_PAGE - 1);
    *p = (page){ .page = at & mask, .frame = frame & mask, .write = how & 2 };
    return true;
}

static uam_status iomap_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const iomap *t = iomap_of(dev);
    *val = off < sizeof(t->reg) ? t->reg[off / 4] : off == TEST_IOMAP_SET ? t->full
         : off == TEST_IOMAP_COUNT ? t->n : 0;
    return UAM_OK;
}

static uam_status iomap_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    iomap *t = iomap_of(dev);
    if (off < sizeof(t->reg))
        t->reg[off / 4] = (uint32_t)val;
    else if (off == TEST_IOMAP_SET)
        t->full = !test_iomap_set(dev, (uint64_t)t->reg[0] << 32 | t->reg[1],
                                  (uint64_t)t->reg[2] << 32 | t->reg[3], (unsigned)val & 3);
    return UAM_OK;
}

static void iomap_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    iomap *t = iomap_of(uam_device_of(b));
    for (unsigned i = 0; i < 4; i++)
        t->reg[i] = 0;
    t->full = false;
    t->n = 0;
}

static void iomap_save(uam_brick *b, uam_state_writer *w)
{
    const iomap *t = iomap_of(uam_device_of(b));
    for (unsigned i = 0; i < 4; i++)
        uam_state_put_u32(w, t->reg[i]);
    uam_state_put_bool(w, t->full);
    uam_state_put_u32(w, t->n);
    for (unsigned i = 0; i < t->n; i++) {
        uam_state_put_u64(w, t->v[i].page);
        uam_state_put_u64(w, t->v[i].frame);
        uam_state_put_bool(w, t->v[i].write);
    }
}

static void iomap_restore(uam_brick *b, uam_state_reader *r)
{
    iomap *t = iomap_of(uam_device_of(b));
    for (unsigned i = 0; i < 4; i++)
        t->reg[i] = uam_state_get_u32(r);
    t->full = uam_state_get_bool(r);
    const uint32_t n = uam_state_get_u32(r);
    if (n > TEST_IOMAP_PAGES)
        uam_state_fail(r, "%u pages, more than there is room for", (unsigned)n);
    t->n = uam_state_ok(r) ? n : 0;
    for (unsigned i = 0; i < t->n; i++) {
        t->v[i].page = uam_state_get_u64(r);
        t->v[i].frame = uam_state_get_u64(r);
        t->v[i].write = uam_state_get_bool(r);
    }
}

static const uam_device_ops iomap_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,iomap", .reset = iomap_reset,
               .save = iomap_save, .restore = iomap_restore },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4, .read = iomap_read, .write = iomap_write,
};

uam_device *test_iomap_create(uam_machine *m, const char *name)
{
    iomap *t = uam_device_new(m, name, sizeof(*t), &iomap_ops);
    if (!t)
        return NULL;
    uam_port_offer_dma_map(&t->dev.brick, "dma-map", &iomap_map_ops, t);
    return &t->dev;
}
