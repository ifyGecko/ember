/*
 * test_finisher.c - Test finisher (uam/dev/test_finisher.h).
 */
#include <stdlib.h>

#include "uam/dev/test_finisher.h"

#define FINISHER_FAIL  0x3333u
#define FINISHER_PASS  0x5555u
#define FINISHER_RESET 0x7777u

typedef struct finisher {
    uam_device    dev;
    uam_finish_fn finish;
    void         *ctx;
} finisher;

static uam_status test_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status test_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    finisher *t = UAM_CONTAINER_OF(d, finisher, dev);
    if (size == 1) {   /* the byte commands, for 8-bit CPUs */
        if (off == 0 && (v & 0xFF) == 0x55)
            t->finish(t->ctx, 0);
        else if (off == 0 && (v & 0xFF) == 0x77)
            t->finish(t->ctx, -1);
        else if (off == 1)
            t->finish(t->ctx, (int64_t)((v & 0xFF) ? (v & 0xFF) : 1));
        return UAM_OK;
    }
    if (off != 0 || size != 4)
        return UAM_OK;
    /* The command is in the low 16 bits and the exit code in the high 16.
     * A big-endian guest's MMIO access arrives byte-swapped, so accept the
     * command from whichever half carries it (this finisher is a test aid and
     * must work regardless of guest byte order). */
    uint32_t lo = v & 0xFFFF, hi = (v >> 16) & 0xFFFF;
    uint32_t cmd, code;
    if (lo == FINISHER_PASS || lo == FINISHER_FAIL || lo == FINISHER_RESET) {
        cmd = lo;
        code = hi;
    } else {
        cmd = hi;
        code = lo;
    }
    switch (cmd) {
    case FINISHER_PASS:  t->finish(t->ctx, 0); break;
    case FINISHER_FAIL:  t->finish(t->ctx, (int64_t)(code ? code : 1)); break;
    case FINISHER_RESET: t->finish(t->ctx, -1); break;
    default: break;
    }
    return UAM_OK;
}

static void test_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    free(UAM_CONTAINER_OF(d, finisher, dev));
}

static const uam_device_ops test_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,test-finisher",
               .flags = UAM_BRICK_STATELESS, .destroy = test_destroy },
    .read = test_read,
    .write = test_write,
};

uam_device *uam_test_finisher_create(uam_machine *m, const char *name, uam_finish_fn finish,
                                     void *ctx)
{
    finisher *t = uam_device_new(m, name, sizeof(*t), &test_ops);
    if (!t)
        return NULL;
    t->finish = finish;
    t->ctx = ctx;
    return &t->dev;
}

/* TEMPORARY (stage 3b) */
uam_device *uam_test_finisher_create_unplaced(const char *name, uam_finish_fn finish, void *ctx)
{
    finisher *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    uam_device_init(&t->dev, &test_ops, name);
    t->finish = finish;
    t->ctx = ctx;
    return &t->dev;
}
