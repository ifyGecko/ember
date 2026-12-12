/*
 * ipi.c - Inter-processor interrupt doorbells (uam/dev/ipi.h).
 *
 * The doorbells are a table (uam/regs.h) built for each device's processor count: reset,
 * peek and the names tools show come from it. A doorbell's read and write, the path
 * one processor interrupts another by, are served by the device's own ops in front of
 * the table. A write past the last doorbell goes to the table, which ignores it; a read
 * there gives 0 in the read op itself, as the table would.
 */
#include <stdlib.h>

#include "uam/dev/ipi.h"
#include "uam/regs.h"

typedef struct ipi {
    uam_reg_device rd;      /* first: a table device is a device */
    unsigned       n;
    uam_reg_table *table;   /* this device's (its count follows n); destroy frees it */
    uam_signal     line[];
} ipi;

static ipi *to_ipi(uam_device *d) { return UAM_CONTAINER_OF(d, ipi, rd.dev); }

/* The table of n doorbells: one line-backed register per processor. */
static uam_reg_table *table_new(unsigned n)
{
    uam_reg_table *t = calloc(1, sizeof(*t) + sizeof(uam_reg));
    if (!t)
        return NULL;
    uam_reg *r = (uam_reg *)(t + 1);
    *r = (uam_reg){ .name = "DOORBELL", .off = 0, .width = 4, .count = (uint16_t)n,
                    .stride = 4, UAM_REG_LINE_AT(ipi, line) };
    t->name = "ipi";
    t->regs = r;
    t->nregs = 1;
    return t;
}

static uam_status ipi_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    ipi *p = to_ipi(d);
    *val = off / 4 < p->n ? (uint64_t)p->line[off / 4].level : 0;
    return UAM_OK;
}

static uam_status ipi_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    ipi *p = to_ipi(d);
    if (off / 4 < p->n) {
        uam_signal_set(&p->line[off / 4], val != 0);
        return UAM_OK;
    }
    return uam_regs_write(d, off, size, val);
}

static void ipi_destroy(uam_brick *brick)
{
    free(to_ipi(uam_device_of(brick))->table);
}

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

/* Reset (the table's): every line lowered, in processor order. */
static const uam_device_ops ipi_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,ipi", .reset = uam_regs_reset,
               .save = ipi_save, .restore = ipi_restore, .describe = uam_regs_describe,
               .destroy = ipi_destroy },
    .impl_min = 4, .impl_max = 4, .read = ipi_read, .write = ipi_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_ipi_create(uam_machine *m, const char *name, unsigned n_cpus)
{
    if (n_cpus < 1 || n_cpus > UAM_IPI_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, "ipi", "%s: %u processors (1..%u)", name ? name : "", n_cpus,
                UAM_IPI_MAX_CPUS);
        return NULL;
    }
    uam_reg_table *t = table_new(n_cpus);
    if (!t)
        return NULL;
    ipi *p = uam_reg_device_new(m, name, sizeof(*p) + n_cpus * sizeof(uam_signal), &ipi_ops,
                                t);
    if (!p) {
        free(t);
        return NULL;
    }
    p->n = n_cpus;
    p->table = t;
    for (unsigned i = 0; i < n_cpus; i++)
        uam_signal_init(&p->line[i]);
    uam_line_outs(&p->rd.dev.brick, "out", p->line, n_cpus);
    return &p->rd.dev;
}
