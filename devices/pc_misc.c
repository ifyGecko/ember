/*
 * pc_misc.c - System Control Port A, POST-code latch and debug console port
 * (uam/dev/pc_misc.h).
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/dev/pc_misc.h"
#include "uam/regs.h"

/* ---- System Control Port A ----------------------------------------------- */

/* One register in a table (uam/regs.h): its name, reset, peek and listing come from
 * it. The read and write ops serve every access themselves: any offset and size reach
 * the register (uam_pci_cam_passthrough hands it the byte accesses around
 * CONFIG_ADDRESS at offsets 1 to 3), which a table does not describe. */

typedef struct sysctl {
    uam_reg_device rd;    /* first: a table device is a device */
    uam_signal reset, a20;
    uint8_t    val;
} sysctl;

static sysctl *to_sysctl(uam_device *d) { return UAM_CONTAINER_OF(d, sysctl, rd.dev); }

static uam_status sysctl_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = to_sysctl(d)->val;
    return UAM_OK;
}

static uam_status sysctl_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off; (void)size;
    sysctl *s = to_sysctl(d);
    bool rise = (v & 1) && !(s->val & 1);
    s->val = (uint8_t)v & 0x03;
    uam_signal_set(&s->a20, (s->val >> 1) & 1);   /* bit 1: A20 gate */
    if (rise) {
        uam_signal_set(&s->reset, 1);
        uam_signal_set(&s->reset, 0);
    }
    return UAM_OK;
}

/* After the register's reset value (0): both lines low. */
static void sysctl_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    sysctl *s = UAM_CONTAINER_OF(rd, sysctl, rd);
    uam_signal_set(&s->reset, 0);
    uam_signal_set(&s->a20, 0);
}

static const uam_field sysctl_fields[] = { { "RESET", 0, 1 }, { "A20", 1, 1 } };

static const uam_reg sysctl_regs[] = {
    { .name = "PORT92", .off = 0, .width = 1, UAM_REG_AT(sysctl, val), .wmask = 0x03,
      .fields = sysctl_fields, .nfields = 2 },
};

static const uam_reg_table sysctl_table = {
    .name = "port92", .regs = sysctl_regs, .nregs = 1, .reset = sysctl_reset_hook,
};

static void sysctl_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_state_put_u8(w, to_sysctl(d)->val);
}
static void sysctl_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    sysctl *s = to_sysctl(d);
    s->val = uam_state_get_u8(r);
    s->a20.level = (s->val >> 1) & 1;   /* its receiver keeps its own input level */
}
static const uam_device_ops sysctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,port92", .reset = uam_regs_reset,
               .save = sysctl_save, .restore = sysctl_restore, .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = sysctl_read, .write = sysctl_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_pc_sysctl_create(uam_machine *m, const char *name)
{
    sysctl *s = uam_reg_device_new(m, name, sizeof(*s), &sysctl_ops, &sysctl_table);
    if (!s)
        return NULL;
    uam_signal_init(&s->reset);
    uam_signal_init(&s->a20);
    uam_line_out(&s->rd.dev.brick, "reset", &s->reset);
    uam_line_out(&s->rd.dev.brick, "a20", &s->a20);
    return &s->rd.dev;
}

/* ---- the A20 gate ---------------------------------------------------------- */

typedef struct a20gate {
    uam_device dev;
    uam_signal a20m;
    uint8_t    in;          /* bit n: enable input n */
} a20gate;

static a20gate *to_a20(uam_device *d) { return UAM_CONTAINER_OF(d, a20gate, dev); }

static void a20_gate_input(void *ctx, unsigned n, int level)
{
    a20gate *g = to_a20(ctx);
    if (n >= 8)
        return;
    g->in = level ? (uint8_t)(g->in | (1u << n)) : (uint8_t)(g->in & ~(1u << n));
    uam_signal_set(&g->a20m, g->in == 0);   /* masked while no input enables A20 */
}

static void a20_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_state_put_u8(w, to_a20(d)->in);
    uam_state_put_signal(w, &to_a20(d)->a20m);
}

static void a20_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    to_a20(d)->in = uam_state_get_u8(r);
    uam_state_get_signal(r, &to_a20(d)->a20m);
}

static const uam_device_ops a20_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,a20-gate", .save = a20_save,
               .restore = a20_restore },
};

uam_device *uam_a20_gate_create(uam_machine *m, const char *name)
{
    a20gate *g = uam_device_new(m, name, sizeof(*g), &a20_ops);
    if (!g)
        return NULL;
    uam_signal_init(&g->a20m);
    g->a20m.level = 1;   /* no input enables A20 yet */
    uam_line_out(&g->dev.brick, "a20m", &g->a20m);
    uam_line_ins(&g->dev.brick, "in", a20_gate_input, &g->dev, 0, 8);
    return &g->dev;
}

/* ---- POST codes ---------------------------------------------------------- */

/* One register in a table, as port 92's: the ops serve every access (port 0x80 is the
 * I/O delay port, written in loops; any offset and size reach the latch). */

typedef struct postcode {
    uam_reg_device rd;    /* first: a table device is a device */
    uint8_t    last;
} postcode;

static postcode *to_post(uam_device *d) { return UAM_CONTAINER_OF(d, postcode, rd.dev); }

static uam_status post_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = to_post(d)->last;
    return UAM_OK;
}

static uam_status post_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off;
    postcode *p = to_post(d);
    /* A new code is boot progress (info, uam-run -v); the same byte again is
     * usually an I/O delay write to port 0x80 (debug, -vv). */
    bool changed = (uint8_t)v != p->last;
    p->last = (uint8_t)v;
    uam_log(changed ? UAM_LOG_INFO : UAM_LOG_DEBUG, "post", "code 0x%0*llx", (int)size * 2,
            (unsigned long long)v);
    return UAM_OK;
}

static void post_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_state_put_u8(w, to_post(d)->last);
}
static void post_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    to_post(d)->last = uam_state_get_u8(r);
}

/* The last code survives a reset (the device has no reset op). */
static const uam_reg post_regs[] = {
    { .name = "POST", .off = 0, .width = 1, UAM_REG_AT(postcode, last), .wmask = 0xFF,
      .flags = UAM_REG_KEEP },
};

static const uam_reg_table post_table = { .name = "postcode", .regs = post_regs, .nregs = 1 };

static const uam_device_ops post_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,postcode", .save = post_save,
               .restore = post_restore, .describe = uam_regs_describe },
    .read = post_read, .write = post_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_postcode_create(uam_machine *m, const char *name)
{
    postcode *p = uam_reg_device_new(m, name, sizeof(*p), &post_ops, &post_table);
    if (!p)
        return NULL;
    return &p->rd.dev;
}

uint8_t uam_postcode_last(uam_device *d) { return to_post(d)->last; }

/* ---- debug console ------------------------------------------------------- */

/* One register in a table, as port 92's: the ops serve every access (each byte written
 * is output; any offset and size reach the port). */

typedef struct debugcon {
    uam_reg_device rd;    /* first: a table device is a device */
    uam_chardev *out;
    uint8_t      read_val;
} debugcon;

static debugcon *to_dc(uam_device *d) { return UAM_CONTAINER_OF(d, debugcon, rd.dev); }

static uam_status dc_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = to_dc(d)->read_val;
    return UAM_OK;
}

static uam_status dc_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off; (void)size;
    debugcon *c = to_dc(d);
    uint8_t b = (uint8_t)v;
    if (c->out)
        uam_chardev_write(c->out, &b, 1);
    return UAM_OK;
}

/* DATA reads as the board's constant; it stores nothing. */
static uam_status dc_data_read(uam_reg_device *rd, const uam_reg *r, unsigned i,
                               uint64_t *val)
{
    (void)r; (void)i;
    *val = UAM_CONTAINER_OF(rd, debugcon, rd)->read_val;
    return UAM_OK;
}

static const uam_reg dc_regs[] = {
    { .name = "DATA", .off = 0, .width = 1, .flags = UAM_REG_PURE, .read = dc_data_read },
};

static const uam_reg_table dc_table = { .name = "debug-console", .regs = dc_regs, .nregs = 1 };

static const uam_device_ops dc_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "debug-console", .flags = UAM_BRICK_STATELESS,
               .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = dc_read, .write = dc_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_debugcon_create(uam_machine *m, const char *name, uam_chardev *out,
                                uint8_t read_val)
{
    debugcon *c = uam_reg_device_new(m, name, sizeof(*c), &dc_ops, &dc_table);
    if (!c)
        return NULL;
    c->out = out;
    c->read_val = read_val;
    return &c->rd.dev;
}

/* ---- master abort -------------------------------------------------------- */

#define ABORT_PLACES 256u   /* places reported and counted; power of two */
#define ABORT_HOT    10u    /* listed at the end */

typedef struct abort_place {
    uint64_t key;           /* memory: the page address; I/O: the port address */
    uint64_t reads, writes;
    bool     used;
} abort_place;

#define ABORT_WINDOWS 4u

typedef struct abort_window {
    uint64_t    base, size;
    const char *what;
    bool        per_address;
} abort_window;

typedef struct master_abort {
    uam_device   dev;
    abort_window win[ABORT_WINDOWS];
    unsigned     n_win;
    uint64_t     total, untracked;
    size_t      n_used;
    abort_place table[ABORT_PLACES];
} master_abort;

static master_abort *to_abort(uam_device *d) { return UAM_CONTAINER_OF(d, master_abort, dev); }

static const abort_window *abort_window_of(const master_abort *a, uint64_t addr)
{
    for (unsigned i = 0; i < a->n_win; i++)
        if (addr - a->win[i].base < a->win[i].size)
            return &a->win[i];
    return NULL;
}

/* "0x1234", or "<window> +0x34" */
static void abort_where(const master_abort *a, uint64_t addr, char *buf, size_t n)
{
    const abort_window *w = abort_window_of(a, addr);
    if (w)
        snprintf(buf, n, "%s +0x%llx", w->what, (unsigned long long)(addr - w->base));
    else
        snprintf(buf, n, "0x%llx", (unsigned long long)addr);
}

/* Count an access; the first one to its place is logged. */
static void abort_note(master_abort *a, uint64_t addr, unsigned size, bool is_write, uint64_t v)
{
    const abort_window *w = abort_window_of(a, addr);
    uint64_t key = w && w->per_address ? addr : addr & ~(uint64_t)0xFFF;
    a->total++;
    uint32_t h = (uint32_t)((key * UINT64_C(0x9E3779B97F4A7C15)) >> 56) & (ABORT_PLACES - 1);
    for (uint32_t probe = 0; probe < ABORT_PLACES; probe++) {
        abort_place *p = &a->table[(h + probe) & (ABORT_PLACES - 1)];
        if (!p->used) {
            p->used = true;
            p->key = key;
            a->n_used++;
            char where[80];
            abort_where(a, addr, where, sizeof(where));
            char at[80];
            uam_origin_format(at, sizeof(at));   /* the accessing instruction */
            if (is_write)
                uam_log(UAM_LOG_WARN, "master-abort", "first write of %u bytes to %s: 0x%llx, nothing "
                        "claims it (dropped)%s", size, where, (unsigned long long)v, at);
            else
                uam_log(UAM_LOG_WARN, "master-abort", "first read of %u bytes at %s: nothing claims it, "
                        "reads all ones%s", size, where, at);
        }
        if (p->key == key) {
            if (is_write) p->writes++; else p->reads++;
            return;
        }
    }
    if (a->untracked++ == 0)
        uam_log(UAM_LOG_WARN, "master-abort", "more than %u places accessed; further ones are only counted",
                ABORT_PLACES);
}

static uam_status abort_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    abort_note(to_abort(d), off, size, false, 0);
    *val = size >= 8 ? ~0ull : (1ull << (8 * size)) - 1;
    return UAM_OK;
}

static uam_status abort_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    abort_note(to_abort(d), off, size, true, v);
    return UAM_OK;
}

static void abort_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    master_abort *a = to_abort(d);
    if (a->total) {
        uam_log(UAM_LOG_WARN, "master-abort", "%llu unclaimed accesses at %zu places%s; most frequent:", (unsigned long long)a->total, a->n_used, a->untracked ? " (and more)" : "");
        bool listed[ABORT_PLACES] = { false };
        for (unsigned n = 0; n < ABORT_HOT; n++) {
            int best = -1;
            for (unsigned i = 0; i < ABORT_PLACES; i++) {
                const abort_place *p = &a->table[i];
                if (p->used && !listed[i]
                    && (best < 0 || p->reads + p->writes > a->table[best].reads + a->table[best].writes))
                    best = (int)i;
            }
            if (best < 0)
                break;
            listed[best] = true;
            const abort_place *p = &a->table[best];
            const abort_window *w = abort_window_of(a, p->key);
            char where[80];
            abort_where(a, p->key, where, sizeof(where));
            uam_log(UAM_LOG_WARN, "master-abort", "  %s%s: %llu reads, %llu writes", where,
                    w && w->per_address ? "" : " (4 KiB page)", (unsigned long long)p->reads,
                    (unsigned long long)p->writes);
        }
    }
}

static const uam_device_ops abort_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,master-abort", .flags = UAM_BRICK_STATELESS,
               .destroy = abort_destroy },
    .read = abort_read, .write = abort_write,
};

uam_device *uam_master_abort_create(uam_machine *m, const char *name)
{
    master_abort *a = uam_device_new(m, name, sizeof(*a), &abort_ops);
    if (!a)
        return NULL;
    return &a->dev;
}

bool uam_master_abort_name_window(uam_device *d, uint64_t base, uint64_t size, const char *what,
                                  bool per_address)
{
    master_abort *a = to_abort(d);
    if (a->n_win == ABORT_WINDOWS)
        return false;
    a->win[a->n_win++] = (abort_window){ .base = base, .size = size, .what = what,
                                         .per_address = per_address };
    return true;
}

/* ---- software SMI port ------------------------------------------------------ */

/* One register in a table, as port 92's: the ops serve every access (the write raises
 * the SMI, whose handler reads the byte back; any offset and size reach the port). */

typedef struct smi_port {
    uam_reg_device rd;    /* first: a table device is a device */
    uam_signal line;
    uint8_t    val;
} smi_port;

static smi_port *to_smi(uam_device *d) { return UAM_CONTAINER_OF(d, smi_port, rd.dev); }

static uam_status smi_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = to_smi(d)->val;
    return UAM_OK;
}

static uam_status smi_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off; (void)size;
    smi_port *p = to_smi(d);
    p->val = (uint8_t)v;
    uam_signal_set(&p->line, 1);
    uam_signal_set(&p->line, 0);
    return UAM_OK;
}

/* Reset (the table's): the byte 0; the line is left as it is. */
static const uam_reg smi_regs[] = {
    { .name = "APM_CNT", .off = 0, .width = 1, UAM_REG_AT(smi_port, val), .wmask = 0xFF },
};

static const uam_reg_table smi_table = { .name = "smi-port", .regs = smi_regs, .nregs = 1 };

static void smi_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_state_put_u8(w, to_smi(d)->val);
}
static void smi_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    to_smi(d)->val = uam_state_get_u8(r);
}

static const uam_device_ops smi_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,smi-port", .reset = uam_regs_reset,
               .save = smi_save, .restore = smi_restore, .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = smi_read, .write = smi_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_smi_port_create(uam_machine *m, const char *name)
{
    smi_port *p = uam_reg_device_new(m, name, sizeof(*p), &smi_ops, &smi_table);
    if (!p)
        return NULL;
    uam_signal_init(&p->line);
    uam_line_out(&p->rd.dev.brick, "smi", &p->line);
    return &p->rd.dev;
}
