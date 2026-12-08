/*
 * ipi.c - Inter-processor interrupt doorbells (uam/dev/ipi.h).
 */
#include <stdlib.h>

#include "uam/dev/ipi.h"

typedef struct ipi {
    uam_device dev;
    unsigned   n;
    uam_signal line[];
} ipi;

static ipi *to_ipi(uam_device *d) { return UAM_CONTAINER_OF(d, ipi, dev); }

static uam_status ipi_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    ipi *p = to_ipi(d);
    *val = off / 4 < p->n ? (uint64_t)p->line[off / 4].level : 0;
    return UAM_OK;
}

static uam_status ipi_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    ipi *p = to_ipi(d);
    if (off / 4 < p->n)
        uam_signal_set(&p->line[off / 4], val != 0);
    return UAM_OK;
}

static void ipi_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    ipi *p = to_ipi(d);
    for (unsigned i = 0; i < p->n; i++)
        uam_signal_set(&p->line[i], 0);
}

static void ipi_destroy(uam_brick *brick) { free(to_ipi(uam_device_of(brick))); }

static void ipi_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    ipi *p = to_ipi(d);
    uam_state_put_u32(w, p->n);
    for (unsigned i = 0; i < p->n; i++)
        uam_state_put_signal(w, &p->line[i]);
}

static void ipi_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    ipi *p = to_ipi(d);
    uam_state_expect_u32(r, p->n, "ipi processor count");
    for (unsigned i = 0; i < p->n; i++)
        uam_state_get_signal(r, &p->line[i]);
}

static const uam_device_ops ipi_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,ipi", .reset = ipi_reset, .save = ipi_save,
               .restore = ipi_restore, .destroy = ipi_destroy },
    .impl_min = 4, .impl_max = 4, .read = ipi_read, .write = ipi_write,
};

uam_device *uam_ipi_create(uam_machine *m, const char *name, unsigned n_cpus)
{
    if (n_cpus < 1 || n_cpus > UAM_IPI_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, "ipi", "%s: %u processors (1..%u)", name ? name : "", n_cpus,
                UAM_IPI_MAX_CPUS);
        return NULL;
    }
    ipi *p = uam_device_new(m, name, sizeof(*p) + n_cpus * sizeof(uam_signal), &ipi_ops);
    if (!p)
        return NULL;
    p->n = n_cpus;
    for (unsigned i = 0; i < n_cpus; i++)
        uam_signal_init(&p->line[i]);
    return &p->dev;
}

uam_signal *uam_ipi_line(uam_device *d, unsigned n)
{
    ipi *p = to_ipi(d);
    return n < p->n ? &p->line[n] : NULL;
}
