/*
 * trace.c - The runner's bring-up traces (trace.h).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/cpu.h"
#include "uam/i2c.h"
#include "uam/isa.h"
#include "uam/link.h"
#include "uam/regs.h"
#include "uam/spi.h"
#include "uam/slot.h"
#include "uam/wire.h"

#include "trace.h"

unsigned rtrace_flag(const char *tok)
{
    if (!strcmp(tok, "mmio"))       return RT_MMIO;
    if (!strcmp(tok, "sysreg"))     return RT_SYSREG;
    if (!strcmp(tok, "sysreg-all")) return RT_SYSREG_ALL;
    if (!strcmp(tok, "irq"))        return RT_IRQ;
    if (!strcmp(tok, "console"))    return RT_CONSOLE;
    if (!strcmp(tok, "mmio-summary")) return RT_MMIO_SUM;
    if (!strcmp(tok, "dma"))        return RT_DMA;
    if (!strcmp(tok, "link"))       return RT_LINK;
    if (!strcmp(tok, "slot"))       return RT_SLOT;
    if (!strcmp(tok, "i2c"))        return RT_I2C;
    if (!strcmp(tok, "spi"))        return RT_SPI;
    return 0;
}

static void put_origin(FILE *out, bool ok, const uam_origin *o)
{
    if (!ok)
        return;
    fprintf(out, " pc=0x%llx icount=%llu", (unsigned long long)o->pc, (unsigned long long)o->icount);
    if (o->cpu)
        fprintf(out, " hart=%s", o->hart ? o->hart : "?");
}

/* " space=NAME" after a line about space sp, when the machine has more than one. */
static void put_space(const rtrace *t, const rt_space *sp)
{
    if (t->n_spaces > 1)
        fprintf(t->out, " space=%s", uam_brick_name((const uam_brick *)(const void *)sp->space));
}

/* Is an event made now inside the --trace-after window? */
static bool in_window(const rtrace *t, bool *ok, uam_origin *o)
{
    *ok = uam_origin_get(o);
    return *ok ? o->icount >= t->after : t->after == 0;
}

/* ---- device accesses --------------------------------------------------------- */

/* " reg=NAME" for a device that names its registers: the one at off now (after the
 * access), nothing when no register is there. */
static void put_reg_name(FILE *out, const uam_device *dev, uint64_t off, bool is_write)
{
    char buf[128];
    if (uam_device_reg_name(dev, off, is_write, buf, sizeof(buf)))
        fprintf(out, " reg=%s", buf);
}

static rt_reg *reg_get(rtrace *t, unsigned space, uint64_t addr)
{
    uint32_t h = (uint32_t)(((addr + space) * UINT64_C(0x9E3779B97F4A7C15)) >> 40)
               & (RT_MMIO_SLOTS - 1);
    for (uint32_t k = 0; k < RT_MMIO_SLOTS; k++) {
        rt_reg *e = &t->reg[(h + k) & (RT_MMIO_SLOTS - 1)];
        if (e->used && e->addr == addr && e->space == space)
            return e;
        if (!e->used) {
            if (t->n_reg * 4 >= RT_MMIO_SLOTS * 3)
                return NULL;
            *e = (rt_reg){ .used = true, .space = space, .addr = addr, .read_const = true };
            t->n_reg++;
            return e;
        }
    }
    return NULL;
}

static void reg_count(rtrace *t, unsigned space, const uam_region *r, uint64_t addr,
                      bool is_write, uint64_t val, uam_status st, const uam_origin *o, bool ok)
{
    rt_reg *e = reg_get(t, space, addr);
    if (!e) {
        t->reg_dropped++;
        return;
    }
    if (!e->reads && !e->writes) {
        const uam_region_info ri = r ? uam_region_info_of(r) : (uam_region_info){ 0 };
        e->region = r ? ri.name : NULL;
        e->off = r ? addr - ri.base : 0;
        e->dev = r ? ri.dev : NULL;
        e->first_pc = ok ? o->pc : 0;
    }
    if (st != UAM_OK)
        e->faulted = true;
    if (is_write) {
        e->writes++;
        e->last_write = val;
    } else {
        if (!e->reads)
            e->first_read = val;
        else if (val != e->first_read)
            e->read_const = false;
        e->reads++;
        e->last_read = val;
    }
}

static void on_dev(void *ctx, const uam_region *r, uint64_t addr, unsigned size, bool is_write,
                   uint64_t val, uam_status st)
{
    const rt_space *sp = ctx;
    rtrace *t = sp->t;
    /* A bus-timed hart's access is seen after the device served it: its time is the hart's
     * cycles less what the access stalled it by (taken here for every access, so that the
     * next one's is its own). */
    uint64_t stall = 0;
    if (t->timed) {
        const uint64_t s = uam_hart_stalled_cycles(t->timed);
        stall = s - t->timed_stalled;
        t->timed_stalled = s;
    }
    if (t->mmio_hi && (addr < t->mmio_lo || addr >= t->mmio_hi))
        return;
    uam_origin o;
    bool ok;
    if (!in_window(t, &ok, &o))
        return;
    reg_count(t, sp->index, r, addr, is_write, val, st, &o, ok);
    if (!(t->flags & RT_MMIO))
        return;
    const uam_device *dev = NULL;
    uint64_t off = 0;
    if (r) {
        const uam_region_info ri = uam_region_info_of(r);
        fprintf(t->out, "mmio: %c %u 0x%llx %s+0x%llx = 0x%0*llx", is_write ? 'w' : 'r', size,
                (unsigned long long)addr, ri.name ? ri.name : "?",
                (unsigned long long)(addr - ri.base), (int)size * 2, (unsigned long long)val);
        dev = ri.dev;
        off = addr - ri.base;
    } else {
        fprintf(t->out, "mmio: %c %u 0x%llx unmapped = 0x%0*llx", is_write ? 'w' : 'r', size,
                (unsigned long long)addr, (int)size * 2, (unsigned long long)val);
    }
    if (st != UAM_OK)
        fprintf(t->out, " (%s)", uam_status_str(st));
    if (dev && uam_device_ops_of(dev)->regs)
        put_reg_name(t->out, dev, off, is_write);
    put_space(t, sp);
    put_origin(t->out, ok, &o);
    if (ok && t->timed && uam_machine_hart(t->m, o.cpu) == t->timed)
        fprintf(t->out, " cycle=%llu", (unsigned long long)(uam_hart_cycles(t->timed) - stall));
    fputc('\n', t->out);
}

/* ---- system registers -------------------------------------------------------- */

static rt_sysreg *sr_get(rtrace *t, uint32_t id)
{
    uint32_t h = (id * 2654435761u) & (RT_SYSREG_SLOTS - 1);
    for (uint32_t k = 0; k < RT_SYSREG_SLOTS; k++) {
        rt_sysreg *e = &t->sr[(h + k) & (RT_SYSREG_SLOTS - 1)];
        if (e->used && e->id == id)
            return e;
        if (!e->used) {
            if (t->n_sr * 4 >= RT_SYSREG_SLOTS * 3)
                return NULL;
            *e = (rt_sysreg){ .used = true, .id = id };
            t->n_sr++;
            return e;
        }
    }
    return NULL;
}

static void on_sysreg(void *ctx, uam_cpu *cpu, uint32_t id, bool write, uint64_t val, uam_status st)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    /* Only accesses in the window count: "first" is the first one from --trace-after on. */
    if (!in_window(t, &ok, &o))
        return;
    rt_sysreg *e = sr_get(t, id);
    bool first = false;
    if (e) {
        first = write ? e->writes == 0 : e->reads == 0;
        if (!e->reads && !e->writes)
            e->first_pc = cpu->insn_pc;
        if (write) e->writes++; else e->reads++;
        if (st != UAM_OK) e->fails++;
    } else if (!t->sr_dropped++) {
        fprintf(t->out, "sysreg: more than %u system registers accessed: the first accesses of "
                "the others are not reported (only those that fault)\n", t->n_sr);
    }
    if (!(t->flags & RT_SYSREG_ALL) && !first && st == UAM_OK)
        return;
    fprintf(t->out, "sysreg: %s%s 0x%x %s 0x%llx", (t->flags & RT_SYSREG_ALL) || !first ? "" : "first ",
            write ? "write" : "read", id, write ? "<-" : "=", (unsigned long long)val);
    if (st != UAM_OK)
        fprintf(t->out, " (%s: the guest takes a system register exception)", uam_status_str(st));
    put_origin(t->out, ok, &o);
    fputc('\n', t->out);
}

/* ---- interrupt inputs and wires --------------------------------------------------
 *
 * A hart's interrupt inputs are seen at the hart (the processor observer), whatever drives
 * them: a wire, a board's own sink, a tool. Every other line is seen on the wire that
 * carries it: while this trace is on, the machine taps its wires (wire.h); off, the wires
 * are plain signals again. A hart input a wire changes is printed once, as the wire.
 */

static rt_irq_line *irq_slot(rtrace *t, const uam_line *in, unsigned cpu, unsigned line)
{
    for (uint32_t i = 0; i < t->n_irq; i++)
        if (in ? t->irq[i].in == in : !t->irq[i].in && t->irq[i].cpu == cpu && t->irq[i].line == line)
            return &t->irq[i];
    if (t->n_irq == UAM_ARRAY_LEN(t->irq))
        return NULL;
    rt_irq_line *l = &t->irq[t->n_irq++];
    *l = (rt_irq_line){ .in = in, .cpu = cpu, .line = line };
    return l;
}

static void irq_count(rtrace *t, const uam_line *in, unsigned cpu, unsigned line, int level)
{
    rt_irq_line *l = irq_slot(t, in, cpu, line);
    if (l) {
        if (level) l->rises++; else l->falls++;
        l->level = level;
    } else {
        t->irq_dropped++;
    }
}

/* An input's path; a hart input number its ISA publishes no end for: "hart0:#N". */
static const char *irq_path(const rtrace *t, const rt_irq_line *l, char *buf, size_t n)
{
    if (l->in)
        return uam_line_path(l->in, buf, n);
    snprintf(buf, n, "%s:#%u", uam_brick_name(uam_hart_brick(uam_machine_hart(t->m, l->cpu))),
             l->line);
    return buf;
}

static void irq_origin(rtrace *t, bool ok, const uam_origin *o)
{
    if (ok)
        fprintf(t->out, " icount=%llu (%s at pc=0x%llx)", (unsigned long long)o->icount,
                o->hart ? o->hart : "?", (unsigned long long)o->pc);
    fputc('\n', t->out);
}

static void on_irq_input(void *ctx, uam_cpu *cpu, unsigned line, int level)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    const uam_line *in = uam_brick_input_line(uam_cpu_brick(cpu), line);
    const bool printed = in && in == t->wired_in;
    t->wired_in = NULL;
    if (!in_window(t, &ok, &o))
        return;
    irq_count(t, in, cpu->index, line, level);
    if (printed)
        return;
    char path[200];
    rt_irq_line l = { .in = in, .cpu = cpu->index, .line = line };
    fprintf(t->out, "irq-in: %s = %d", irq_path(t, &l, path, sizeof(path)), level);
    irq_origin(t, ok, &o);
}

static void on_wire(void *ctx, const uam_line *out, const uam_line *in, int level)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    const bool hart = uam_brick_kind(uam_line_brick(in)) == UAM_KIND_HART;
    /* The hart's observer counts it, next, if the change reaches the hart. */
    t->wired_in = hart && !uam_line_driven(in) ? in : NULL;
    if (!in_window(t, &ok, &o))
        return;
    if (!hart)
        irq_count(t, in, 0, 0, level);
    char a[200], b[200];
    fprintf(t->out, "irq-in: %s -> %s = %d", uam_line_path(out, a, sizeof(a)),
            uam_line_path(in, b, sizeof(b)), level);
    if (uam_line_driven(in))
        fputs(" (held high by a tool)", t->out);
    irq_origin(t, ok, &o);
}

/* ---- slots ----------------------------------------------------------------------- */

static void on_slot(void *ctx, uam_slot *s, uam_device *out, uam_device *in)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    if (!in_window(t, &ok, &o))
        return;
    fprintf(t->out, "slot: %s:", uam_brick_name(&uam_slot_device(s)->brick));
    if (out)
        fprintf(t->out, " %s out%s", uam_brick_name(&out->brick), in ? "," : "");
    if (in)
        fprintf(t->out, " %s in", uam_brick_name(&in->brick));
    fprintf(t->out, " at tick %llu", (unsigned long long)uam_clock_now(uam_machine_clock(t->m)));
    irq_origin(t, ok, &o);
}

/* The positions of a bus that answered, " t0 t2" or " nobody", and the tick. */
static void bus_answered(rtrace *t, uint64_t answered)
{
    for (unsigned k = 0; k < 64; k++)
        if (answered >> k & 1)
            fprintf(t->out, " t%u", k);
    if (!answered)
        fputs(" nobody", t->out);
    fprintf(t->out, " at tick %llu", (unsigned long long)uam_clock_now(uam_machine_clock(t->m)));
}

/* ---- I2C buses ------------------------------------------------------------------- */

/* "i2c: i2c0: start 0x50 write: ack t0 at tick N", "write 0x12: ack t0", "read 0x34, more: t0",
 * "read 0xff, last: nobody", "stop: t0": the positions that answered, "nobody" for none. */
static void on_i2c(void *ctx, uam_device *bus, const uam_i2c_event *e)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    if (!in_window(t, &ok, &o))
        return;
    fprintf(t->out, "i2c: %s: ", uam_brick_name(&bus->brick));
    switch (e->kind) {
    case UAM_I2C_START:
        fprintf(t->out, "start 0x%02x %s: %s", e->addr, e->read ? "read" : "write",
                e->ack ? "ack" : "nack");
        break;
    case UAM_I2C_WRITE:
        fprintf(t->out, "write 0x%02x: %s", e->byte, e->ack ? "ack" : "nack");
        break;
    case UAM_I2C_READ:
        fprintf(t->out, "read 0x%02x, %s:", e->byte, e->ack ? "more" : "last");
        break;
    case UAM_I2C_STOP:
        fputs("stop:", t->out);
        break;
    }
    bus_answered(t, e->answered);
    irq_origin(t, ok, &o);
}

/* ---- SPI buses ------------------------------------------------------------------- */

/* "spi: spi0: select1 up: t1 at tick N", "select1 down: nobody" (its position empty),
 * "0x90 out, 0xff in, 8 bits, mode 0: t1": the positions the word reached. */
static void on_spi(void *ctx, uam_device *bus, const uam_spi_event *e)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    if (!in_window(t, &ok, &o))
        return;
    fprintf(t->out, "spi: %s: ", uam_brick_name(&bus->brick));
    if (e->kind == UAM_SPI_SELECT)
        fprintf(t->out, "select%u %s:", e->position, e->on ? "up" : "down");
    else
        fprintf(t->out, "0x%x out, 0x%x in, %u bits, mode %u:", e->out, e->in, e->bits, e->mode);
    bus_answered(t, e->answered);
    irq_origin(t, ok, &o);
}

/* ---- exceptions and interrupt entries ------------------------------------------- */

static void exc_count(rtrace *t, unsigned kind, unsigned cpu, uint64_t cause, uint64_t pc,
                      uint64_t tval, uint64_t icount)
{
    for (uint32_t i = 0; i < t->n_exc; i++) {
        rt_exc *e = &t->exc[i];
        if (e->kind == kind && e->cpu == cpu && e->cause == cause && e->pc == pc) {
            e->count++;
            e->last_tval = tval;
            return;
        }
    }
    if (t->n_exc == RT_EXC_SLOTS) {
        t->exc_dropped++;
        return;
    }
    t->exc[t->n_exc++] = (rt_exc){ .kind = kind, .cpu = cpu, .cause = cause, .pc = pc, .count = 1,
                                   .last_tval = tval, .first_icount = icount };
}

static void on_exception(void *ctx, uam_cpu *cpu, const struct uam_exception *exc)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    if (!in_window(t, &ok, &o))
        return;
    exc_count(t, exc->kind, cpu->index, exc->cause, exc->pc, exc->tval, cpu->icount);
}

static void on_interrupt(void *ctx, uam_cpu *cpu, uint64_t from_pc, uint64_t handler_pc,
                         uint64_t lines)
{
    rtrace *t = ctx;
    uam_origin o;
    bool ok;
    (void)from_pc;
    if (!in_window(t, &ok, &o))
        return;
    exc_count(t, RT_EXC_IRQ, cpu->index, 0, handler_pc, lines, cpu->icount);
}

/* ---- DMA -------------------------------------------------------------------------- */

static void on_dma(void *ctx, const uam_access *acc, const uam_region *r, uint64_t addr,
                   size_t len, bool is_write, uam_status st)
{
    const rt_space *sp = ctx;
    rtrace *t = sp->t;
    uam_origin o;
    bool ok;
    if (!in_window(t, &ok, &o))
        return;
    fprintf(t->out, "dma: %c %zu 0x%llx", is_write ? 'w' : 'r', len, (unsigned long long)addr);
    if (r) {
        const uam_region_info ri = uam_region_info_of(r);
        fprintf(t->out, " %s+0x%llx", ri.name ? ri.name : "?", (unsigned long long)(addr - ri.base));
    }
    if (acc->master)   /* the device that made it */
        fprintf(t->out, " by %s", uam_brick_name(acc->master));
    if (st != UAM_OK)
        fprintf(t->out, " (%s)", uam_status_str(st));
    put_space(t, sp);
    put_origin(t->out, ok, &o);
    fputc('\n', t->out);
}

/* ---- console ------------------------------------------------------------------ */

static void console_flush(rtrace *t)
{
    if (!t->len && !t->line_origin_ok)
        return;
    if (!t->line_origin_ok || t->line_origin.icount >= t->after) {
        fputs("console:", t->out);
        if (t->line_origin_ok)
            fprintf(t->out, " icount=%llu pc=0x%llx", (unsigned long long)t->line_origin.icount,
                    (unsigned long long)t->line_origin.pc);
        fputs(" \"", t->out);
        for (size_t i = 0; i < t->len; i++) {
            unsigned char c = (unsigned char)t->line[i];
            if (c == '"' || c == '\\')
                fprintf(t->out, "\\%c", c);
            else if (c >= 0x20 && c < 0x7f)
                fputc(c, t->out);
            else
                fprintf(t->out, "\\x%02x", c);
        }
        fputs("\"\n", t->out);
    }
    t->len = 0;
    t->line_origin_ok = false;
}

static void on_console(void *ctx, const uint8_t *buf, size_t len)
{
    rtrace *t = ctx;
    for (size_t i = 0; i < len; i++) {
        if (!t->len && !t->line_origin_ok)
            t->line_origin_ok = uam_origin_get(&t->line_origin);
        if (buf[i] == '\n') {
            console_flush(t);
            continue;
        }
        if (buf[i] == '\r')
            continue;
        t->line[t->len++] = (char)buf[i];
        if (t->len == sizeof(t->line))
            console_flush(t);
    }
}

/* ---- links --------------------------------------------------------------------- */

void rtrace_link(void *ctx, const uam_link_port *p, const uam_link_msg *m, bool out)
{
    rtrace *t = ctx;
    bool ok;
    uam_origin o;
    if (!in_window(t, &ok, &o))
        return;
    fprintf(t->out, "link %s %s time=%llu key=0x%llx flags=0x%x kind=%u len=%u", uam_link_port_name(p),
            out ? "tx" : "rx", (unsigned long long)m->time, (unsigned long long)m->key, m->flags,
            m->kind, m->len);
    if (m->len) {
        fputs(" data=", t->out);
        for (uint32_t i = 0; i < m->len && i < 16; i++)
            fprintf(t->out, "%02x", m->data[i]);
        if (m->len > 16)
            fputs("..", t->out);
    }
    if (!out)       /* where the node's clock stands when the device gets it */
        fprintf(t->out, " at=%llu", (unsigned long long)uam_link_node_time(uam_link_port_node(p)));
    put_origin(t->out, ok, &o);
    fputc('\n', t->out);
}

/* ---- life cycle ---------------------------------------------------------------- */

static void rtrace_attach(rtrace *t, uam_machine *m, uam_chardev *console, FILE *out)
{
    t->m = m;
    t->out = out ? out : stderr;
    t->obs_id = -1;
    t->console = console;
    t->timed = NULL;
    for (unsigned i = 0; (t->flags & RT_MMIO) && i < uam_machine_nharts(m) && !t->timed; i++)
        if (uam_hart_bus_timing(uam_machine_hart(m, i)))
            t->timed = uam_machine_hart(m, i);
    t->timed_stalled = t->timed ? uam_hart_stalled_cycles(t->timed) : 0;
    /* Every space of the machine, its harts' register spaces included. */
    t->n_spaces = 0;
    t->spaces = calloc(uam_machine_nspaces(m) ? uam_machine_nspaces(m) : 1, sizeof(*t->spaces));
    for (unsigned i = 0; t->spaces && i < uam_machine_nspaces(m); i++) {
        rt_space *sp = &t->spaces[t->n_spaces++];
        *sp = (rt_space){ .t = t, .space = uam_machine_space_at(m, i), .index = i,
                          .dev_id = -1, .dma_id = -1 };
        const bool here = !t->only_space || sp->space == t->only_space;
        if (here && (t->flags & (RT_MMIO | RT_MMIO_SUM)))
            sp->dev_id = uam_space_add_dev_observer(sp->space, on_dev, sp);
        if (here && (t->flags & RT_DMA))
            sp->dma_id = uam_space_add_dma_observer(sp->space, on_dma, sp);
    }
    t->line_obs_id = (t->flags & RT_IRQ) ? uam_machine_add_line_observer(m, on_wire, t) : -1;
    t->slot_obs_id = (t->flags & RT_SLOT) ? uam_machine_add_slot_observer(m, on_slot, t) : -1;
    t->i2c_obs_id = (t->flags & RT_I2C) ? uam_machine_add_i2c_observer(m, on_i2c, t) : -1;
    t->spi_obs_id = (t->flags & RT_SPI) ? uam_machine_add_spi_observer(m, on_spi, t) : -1;
    t->wired_in = NULL;
    if (t->flags & (RT_SYSREG | RT_SYSREG_ALL | RT_IRQ | RT_EXC_SUM)) {
        t->obs = (uam_cpu_observer){
            .sysreg = (t->flags & (RT_SYSREG | RT_SYSREG_ALL)) ? on_sysreg : NULL,
            .irq_input = (t->flags & RT_IRQ) ? on_irq_input : NULL,
            .exception = (t->flags & RT_EXC_SUM) ? on_exception : NULL,
            .interrupt = (t->flags & RT_EXC_SUM) ? on_interrupt : NULL,
            .ctx = t,
        };
        t->obs_id = uam_machine_add_cpu_observer(m, &t->obs);
    }
    if ((t->flags & RT_CONSOLE) && console)
        t->console_tap = uam_chardev_add_tap(console, on_console, t);
}

static int sr_cmp(const void *a, const void *b)
{
    const rt_sysreg *x = a, *y = b;
    return x->id < y->id ? -1 : x->id > y->id;
}

static int reg_cmp(const void *a, const void *b)
{
    const rt_reg *x = a, *y = b;
    if (x->space != y->space)
        return x->space < y->space ? -1 : 1;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

/* A register's names at the summary: the read name, the write name, or "R/W" when it
 * was read and written and the two differ. */
static void put_reg_names(FILE *out, const rt_reg *e)
{
    char rn[128], wn[128];
    const char *r = e->reads ? uam_device_reg_name(e->dev, e->off, false, rn, sizeof(rn)) : NULL;
    const char *w = e->writes ? uam_device_reg_name(e->dev, e->off, true, wn, sizeof(wn)) : NULL;
    if (r && w && strcmp(r, w))
        fprintf(out, " reg=%s/%s", r, w);
    else if (r || w)
        fprintf(out, " reg=%s", r ? r : w);
}

static void mmio_summary(rtrace *t)
{
    rt_reg *list = t->n_reg ? malloc(sizeof(*list) * t->n_reg) : NULL;
    uint32_t n = 0;
    for (uint32_t i = 0; list && i < RT_MMIO_SLOTS; i++)
        if (t->reg[i].used)
            list[n++] = t->reg[i];
    if (!n) {
        fprintf(t->out, "mmio: no device register was accessed\n");
        free(list);
        return;
    }
    qsort(list, n, sizeof(*list), reg_cmp);
    fprintf(t->out, "mmio: %u device registers accessed%s (physical address, device+offset):\n", n,
            t->reg_dropped ? " and more not tracked" : "");
    const rt_reg *hot = NULL;
    for (uint32_t i = 0; i < n; i++) {
        const rt_reg *e = &list[i];
        if (!hot || e->reads + e->writes > hot->reads + hot->writes)
            hot = e;
        fprintf(t->out, "mmio:   0x%llx ", (unsigned long long)e->addr);
        if (e->region)
            fprintf(t->out, "%s+0x%llx", e->region, (unsigned long long)e->off);
        else
            fputs("unmapped", t->out);
        fprintf(t->out, ": %llu reads", (unsigned long long)e->reads);
        if (e->reads)
            fprintf(t->out, " (%s 0x%llx)", e->read_const ? "always" : "last",
                    (unsigned long long)(e->read_const ? e->first_read : e->last_read));
        fprintf(t->out, ", %llu writes", (unsigned long long)e->writes);
        if (e->writes)
            fprintf(t->out, " (last 0x%llx)", (unsigned long long)e->last_write);
        fprintf(t->out, "%s, first pc=0x%llx", e->faulted ? ", some faulted" : "",
                (unsigned long long)e->first_pc);
        if (e->space < t->n_spaces)
            put_space(t, &t->spaces[e->space]);
        if (e->dev && uam_device_ops_of(e->dev)->regs)
            put_reg_names(t->out, e);
        fputc('\n', t->out);
    }
    if (n > 1)
        fprintf(t->out, "mmio: most accessed: 0x%llx (%llu reads, %llu writes)\n",
                (unsigned long long)hot->addr, (unsigned long long)hot->reads,
                (unsigned long long)hot->writes);
    free(list);
}

static void exc_summary(rtrace *t)
{
    uint64_t n_exc = 0, n_irq = 0;
    for (uint32_t i = 0; i < t->n_exc; i++) {
        if (t->exc[i].kind == RT_EXC_IRQ) n_irq += t->exc[i].count;
        else                              n_exc += t->exc[i].count;
    }
    fprintf(t->out, "exc: %llu exceptions taken", (unsigned long long)n_exc);
    if (n_exc)
        fputs(" (by kind, cause and pc)", t->out);
    fputs(t->exc_dropped ? ", and more at pcs not tracked:\n" : n_exc ? ":\n" : "\n", t->out);
    for (uint32_t i = 0; i < t->n_exc; i++) {
        const rt_exc *e = &t->exc[i];
        if (e->kind == RT_EXC_IRQ)
            continue;
        fprintf(t->out, "exc:   %s cause=0x%llx pc=0x%llx: %llu time%s, last tval=0x%llx, first icount=%llu",
                uam_exc_kind_str((uam_exc_kind)e->kind), (unsigned long long)e->cause,
                (unsigned long long)e->pc, (unsigned long long)e->count, e->count == 1 ? "" : "s",
                (unsigned long long)e->last_tval, (unsigned long long)e->first_icount);
        if (e->cpu)
            fprintf(t->out, " hart=%s", uam_brick_name(uam_hart_brick(uam_machine_hart(t->m, e->cpu))));
        fputc('\n', t->out);
    }
    fprintf(t->out, "irq: %llu interrupt handler entries%s\n", (unsigned long long)n_irq,
            n_irq ? " (by handler):" : "");
    for (uint32_t i = 0; i < t->n_exc; i++) {
        const rt_exc *e = &t->exc[i];
        if (e->kind != RT_EXC_IRQ)
            continue;
        fprintf(t->out, "irq:   0x%llx: %llu time%s, last lines=0x%llx, first icount=%llu",
                (unsigned long long)e->pc, (unsigned long long)e->count, e->count == 1 ? "" : "s",
                (unsigned long long)e->last_tval, (unsigned long long)e->first_icount);
        if (e->cpu)
            fprintf(t->out, " hart=%s", uam_brick_name(uam_hart_brick(uam_machine_hart(t->m, e->cpu))));
        fputc('\n', t->out);
    }
}

void rtrace_finish(rtrace *t)
{
    if (!t->m)
        return;
    uam_machine *m = t->m;
    if (t->flags & RT_CONSOLE)
        console_flush(t);
    if (t->flags & (RT_MMIO | RT_MMIO_SUM))
        mmio_summary(t);
    if (t->flags & RT_EXC_SUM)
        exc_summary(t);
    if ((t->flags & (RT_SYSREG | RT_SYSREG_ALL)) && t->n_sr) {
        rt_sysreg *list = malloc(sizeof(*list) * t->n_sr);
        uint32_t n = 0;
        for (uint32_t i = 0; list && i < RT_SYSREG_SLOTS; i++)
            if (t->sr[i].used)
                list[n++] = t->sr[i];
        if (list) {
            qsort(list, n, sizeof(*list), sr_cmp);
            fprintf(t->out, "sysreg: %u system registers accessed%s (ids as uam/isa/<arch>.h numbers them):\n",
                    n, t->sr_dropped ? " and more not tracked" : "");
            for (uint32_t i = 0; i < n; i++)
                fprintf(t->out, "sysreg:   0x%x: %llu reads, %llu writes%s, first at pc=0x%llx\n",
                        list[i].id, (unsigned long long)list[i].reads,
                        (unsigned long long)list[i].writes, list[i].fails ? " (some faulted)" : "",
                        (unsigned long long)list[i].first_pc);
        }
        free(list);
    }
    if (t->flags & RT_IRQ) {
        char path[200];
        for (uint32_t i = 0; i < t->n_irq; i++)
            fprintf(t->out, "irq-in: %s: %llu rises, %llu falls, level %d at the stop\n",
                    irq_path(t, &t->irq[i], path, sizeof(path)), (unsigned long long)t->irq[i].rises,
                    (unsigned long long)t->irq[i].falls, t->irq[i].level);
        if (t->irq_dropped)
            fprintf(t->out, "irq-in: %llu changes on lines beyond the first %u not counted\n",
                    (unsigned long long)t->irq_dropped, (unsigned)UAM_ARRAY_LEN(t->irq));
        if (!t->n_irq)
            fprintf(t->out, "irq-in: no hart input and no wire changed level\n");
        for (unsigned c = 0; c < uam_machine_ncpus(m); c++) {
            uam_cpu *cpu = uam_machine_cpu(m, c);
            if (cpu->isa->irq_wakeup && cpu->isa->irq_wakeup(cpu))
                fprintf(t->out, "irq-in: at the stop %s has an interrupt pending and enabled%s\n",
                        uam_brick_name(uam_cpu_brick(cpu)),
                        uam_hart_waiting(uam_cpu_hart(cpu)) ? " (waiting: it wakes)" : " (it is taken at the next instruction "
                        "boundary unless interrupts are globally off)");
        }
    }
    fflush(t->out);
}

void rtrace_restart(rtrace *t)
{
    if (!t->m)
        return;
    if (t->flags & RT_CONSOLE)
        console_flush(t);
    memset(t->sr, 0, sizeof(t->sr));
    t->n_sr = 0;
    t->sr_dropped = 0;
    t->n_irq = 0;
    t->irq_dropped = 0;
    memset(t->reg, 0, sizeof(t->reg));
    t->n_reg = 0;
    t->reg_dropped = 0;
    t->n_exc = 0;
    t->exc_dropped = 0;
}

static void rtrace_detach(rtrace *t)
{
    if (!t->m)
        return;
    for (unsigned i = 0; i < t->n_spaces; i++) {
        if (t->spaces[i].dev_id >= 0)
            uam_space_remove_dev_observer(t->spaces[i].space, t->spaces[i].dev_id);
        if (t->spaces[i].dma_id >= 0)
            uam_space_remove_dma_observer(t->spaces[i].space, t->spaces[i].dma_id);
    }
    free(t->spaces);
    t->spaces = NULL;
    t->n_spaces = 0;
    if (t->flags & (RT_SYSREG | RT_SYSREG_ALL | RT_IRQ | RT_EXC_SUM))
        uam_machine_remove_cpu_observer(t->m, t->obs_id);
    if (t->line_obs_id >= 0)
        uam_machine_remove_line_observer(t->m, t->line_obs_id);
    t->line_obs_id = -1;
    if (t->slot_obs_id >= 0)
        uam_machine_remove_slot_observer(t->m, t->slot_obs_id);
    t->slot_obs_id = -1;
    if (t->i2c_obs_id >= 0)
        uam_machine_remove_i2c_observer(t->m, t->i2c_obs_id);
    t->i2c_obs_id = -1;
    if (t->spi_obs_id >= 0)
        uam_machine_remove_spi_observer(t->m, t->spi_obs_id);
    t->spi_obs_id = -1;
    if ((t->flags & RT_CONSOLE) && t->console)
        uam_chardev_remove_tap(t->console, t->console_tap);
    t->m = NULL;
}

/* ---- the instrument ------------------------------------------------------------ */

typedef struct rt_inst {
    uam_instrument base;
    rtrace        *t;
} rt_inst;

static void rt_destroy(uam_brick *b)
{
    rt_inst *ri = (rt_inst *)(void *)b;
    rtrace_detach(ri->t);
    ri->t->inst = NULL;
}

static const uam_instrument_ops rt_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "uam-run,trace", .destroy = rt_destroy },
};

bool rtrace_place(rtrace *t, uam_machine *m, uam_chardev *console, FILE *out)
{
    t->out = out ? out : stderr;   /* where the runner's other trace lines go as well */
    if (!t->flags)
        return true;
    rt_inst *ri = uam_instrument_new(m, "run-trace", sizeof(*ri), &rt_ops, NULL);
    if (!ri)
        return false;
    ri->t = t;
    t->inst = &ri->base;
    rtrace_attach(t, m, console, out);
    return true;
}

void rtrace_remove(rtrace *t)
{
    uam_instrument_remove(t->inst);
}
