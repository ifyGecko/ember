/*
 * handles.c - A machine's harts, address space and clock as handles (uam/hart.h,
 * uam/space.h, uam/clock.h): what boards, devices and tools call, each on the core
 * object the brick stands for (the processor and its executor, the bus, the scheduler).
 */
#include <stdio.h>

#include "uam/machine_core.h"

/* ---- the machine's bricks --------------------------------------------------------- */

unsigned uam_machine_nharts(const uam_machine *m) { return m->nharts; }

uam_hart *uam_machine_hart(uam_machine *m, unsigned i)
{
    return i < m->nharts ? m->harts[i] : NULL;
}

uam_hart *uam_machine_default_hart(uam_machine *m)
{
    return m->nharts ? m->harts[0] : NULL;
}

uam_bus   *uam_machine_bus(uam_machine *m)   { return &m->bus; }
uam_sched *uam_machine_sched(uam_machine *m) { return &m->sched; }
uam_cpu   *uam_hart_cpu(uam_hart *h)         { return h ? h->cpu : NULL; }
uam_exec  *uam_hart_exec(uam_hart *h)        { return h->exec; }
uam_bus   *uam_space_bus(uam_space *s)       { return s->bus; }
uam_sched *uam_clock_sched(uam_clock *c)     { return c->sched; }

/* ---- harts ------------------------------------------------------------------------- */

uam_brick     *uam_hart_brick(uam_hart *h)        { return &h->brick; }
uam_brick     *uam_space_brick(uam_space *s)      { return &s->brick; }
unsigned       uam_hart_index(const uam_hart *h)  { return h->cpu->index; }
const uam_isa *uam_hart_isa(const uam_hart *h)    { return h->cpu->isa; }
uint64_t       uam_hart_pc(const uam_hart *h)     { return h->cpu->pc; }
void           uam_hart_set_pc(uam_hart *h, uint64_t pc) { uam_cpu_set_pc(h->cpu, pc); }   /* (marks) */
uint64_t       uam_hart_icount(const uam_hart *h) { return h->cpu->icount; }
uam_clock     *uam_hart_clock(const uam_hart *h)  { return h->cpu->clock; }
uint64_t       uam_hart_arch_id(const uam_hart *h) { return h->arch_id; }

uint64_t uam_cpu_arch_id(const uam_cpu *cpu)
{
    return cpu->hart ? cpu->hart->arch_id : cpu->index;
}

void uam_hart_set_arch_id(uam_hart *h, uint64_t id)
{
    uam_machine *m = h->brick.machine;
    if (m && uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its architectural id: the world is "
                "%s", uam_machine_name(m), h->name, uam_world_sealed(m->world) ? "sealed"
                : "refused at sealing");
        return;
    }
    h->arch_id = id;
}

uam_status uam_hart_set_big_endian(uam_hart *h, bool big)
{
    uam_machine *m = h->brick.machine;
    const uam_isa *isa = h->cpu->isa;
    if (m && uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its byte order: the world is %s",
                uam_machine_name(m), h->name, uam_world_sealed(m->world) ? "sealed"
                : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    if ((isa->byte_order == UAM_ORDER_LITTLE && big) || (isa->byte_order == UAM_ORDER_BIG && !big)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its byte order to %s-endian: %s is "
                "%s-endian only", m ? uam_machine_name(m) : "?", h->name, big ? "big" : "little",
                isa->name, big ? "little" : "big");
        return UAM_ERR_INVALID;
    }
    uam_cpu_set_order(h->cpu, big);
    return UAM_OK;
}

bool uam_hart_big_endian(const uam_hart *h)
{
    return h->cpu->endian & UAM_ACC_BE;
}

uam_status uam_hart_set_caches(uam_hart *h, uam_hart_caches c)
{
    uam_machine *m = h->brick.machine;
    if (m && uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting how its caches meet a switch: the "
                "world is %s", uam_machine_name(m), h->name, uam_world_sealed(m->world)
                ? "sealed" : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    if (c != UAM_CACHES_FLUSHED && c != UAM_CACHES_KEPT) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting how its caches meet a switch: %d "
                "is neither UAM_CACHES_FLUSHED nor UAM_CACHES_KEPT",
                m ? uam_machine_name(m) : "?", h->name, (int)c);
        return UAM_ERR_INVALID;
    }
    h->caches = c;   /* checked against the ISA (keeps_scopes) when the world is sealed */
    return UAM_OK;
}

uam_hart_caches uam_hart_caches_of(const uam_hart *h)
{
    return h->caches;
}

/* A setting of a hart before sealing: false (logged) once its world is closed. */
static bool hart_open(const uam_hart *h, const char *what)
{
    uam_machine *m = h->brick.machine;
    if (m && uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting %s: the world is %s",
                uam_machine_name(m), h->name, what, uam_world_sealed(m->world) ? "sealed"
                : "refused at sealing");
        return false;
    }
    return true;
}

uam_status uam_hart_set_clock(uam_hart *h, uam_clock *c)
{
    if (!c) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: setting its clock: no clock", h->name);
        return UAM_ERR_INVALID;
    }
    if (!hart_open(h, "its clock"))
        return UAM_ERR_SEALED;
    h->cpu->clock = c;   /* checked at sealing: a clock of its machine (fit_rules) */
    return UAM_OK;
}

uam_status uam_hart_set_unit_cost(uam_hart *h, bool unit)
{
    if (!hart_open(h, "unit cost"))
        return UAM_ERR_SEALED;
    h->unit_cost = unit;
    return UAM_OK;
}

uam_status uam_hart_set_bus_timing(uam_hart *h, bool on)
{
    if (!hart_open(h, "bus timing"))
        return UAM_ERR_SEALED;
    h->bus_timing = on;   /* checked at sealing (fit_rules), carried out by clocks_seal */
    return UAM_OK;
}

bool uam_hart_bus_timing(const uam_hart *h)
{
    return h->bus_timing;
}

uint64_t uam_hart_cycles(const uam_hart *h)
{
    return uam_clock_is_cycle(h->cpu->clock) ? h->cpu->cycles : 0;
}

uint64_t uam_hart_stalled_cycles(const uam_hart *h)
{
    return h->stalled;
}

uint64_t uam_hart_idle_cycles(const uam_hart *h)
{
    return uam_clock_is_cycle(h->cpu->clock) ? uam_cycle_of(h->cpu->clock)->idle : 0;
}

void uam_hart_set_reset_pc(uam_hart *h, uint64_t pc)
{
    h->reset_pc = pc;
    h->own_reset_pc = true;
}

uint64_t uam_hart_reset_pc(const uam_hart *h)
{
    return h->own_reset_pc ? h->reset_pc : h->brick.machine->reset_pc;
}

uam_status uam_hart_set_space(uam_hart *h, uam_space *s)
{
    uam_machine *m = h ? h->brick.machine : NULL;
    if (!h || !s || !m) {
        uam_log(UAM_LOG_ERROR, "machine", "setting the space of hart %s: %s",
                h && h->name ? h->name : "?", !h ? "no hart" : !s ? "no space"
                : "the hart is not placed in a machine");
        return UAM_ERR_INVALID;
    }
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its space: the world is %s",
                uam_machine_name(m), h->name, uam_world_sealed(m->world) ? "sealed"
                : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    if (s->regs_of) {
        char a[160];
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its space: %s is a register space, "
                "which no hart executes in", uam_machine_name(m), h->name,
                uam_brick_path(&s->brick, a, sizeof(a)));
        return UAM_ERR_INVALID;
    }
    h->space = s;   /* checked (fit) and bound when the world is sealed */
    return UAM_OK;
}

uam_space *uam_hart_space(const uam_hart *h)
{
    return h->space ? h->space : &h->brick.machine->space;
}

/* The bus of register space `which` of cpu's hart, and the address of register n there;
 * NULL when nothing can serve it (no such space was placed, nothing is mapped there). */
static uam_bus *reg_bus(const uam_cpu *cpu, unsigned which, uint64_t n, uint64_t *addr,
                        unsigned *width)
{
    const uam_hart *h = cpu->hart;
    if (!h || !h->reg_spaces || which >= cpu->isa->n_reg_spaces || !h->reg_spaces[which])
        return NULL;
    uam_bus *bus = h->reg_spaces[which]->bus;
    *width = cpu->isa->reg_spaces[which].width;
    *addr = n * *width;
    return bus->unmapped || uam_bus_find(bus, *addr) ? bus : NULL;
}

uam_status uam_cpu_reg_space_read(uam_cpu *cpu, unsigned which, uint64_t n, uint64_t *val)
{
    uint64_t addr;
    unsigned width;
    uam_bus *bus = reg_bus(cpu, which, n, &addr, &width);
    return bus ? uam_bus_read(bus, addr, width, UAM_ACC_LE | UAM_ACC_PHYS, val) : UAM_ERR_INVALID;
}

uam_status uam_cpu_reg_space_write(uam_cpu *cpu, unsigned which, uint64_t n, uint64_t val)
{
    uint64_t addr;
    unsigned width;
    uam_bus *bus = reg_bus(cpu, which, n, &addr, &width);
    return bus ? uam_bus_write(bus, addr, width, UAM_ACC_LE | UAM_ACC_PHYS, val) : UAM_ERR_INVALID;
}
bool           uam_hart_waiting(const uam_hart *h) { return h->cpu->waiting; }

/* The register `name` of the ISA's debugger view, if it is at most 64 bits wide. */
static const uam_gdb_arch *reg_find(const uam_hart *h, const char *name, unsigned *regno)
{
    const uam_gdb_arch *a = h->cpu->isa->gdb;
    if (!a || !uam_isa_reg_by_name(h->cpu->isa, name, regno) || *regno >= a->n_regs)
        return NULL;
    unsigned bytes = a->reg_sizes ? a->reg_sizes[*regno] : a->reg_bytes;
    return bytes <= 8 ? a : NULL;
}

uam_status uam_hart_reg_read(uam_hart *h, const char *name, uint64_t *val)
{
    unsigned regno;
    const uam_gdb_arch *a = reg_find(h, name, &regno);
    if (!a || !a->read_reg)
        return UAM_ERR_INVALID;
    uam_cpu_fp_fold(h->cpu);   /* the float status as the guest reads it */
    uint64_t v = 0;
    if (!a->read_reg(h->cpu, regno, &v))
        return UAM_ERR_INVALID;
    *val = v;
    return UAM_OK;
}

uam_status uam_hart_reg_write(uam_hart *h, const char *name, uint64_t val)
{
    unsigned regno;
    const uam_gdb_arch *a = reg_find(h, name, &regno);
    if (!a || !a->write_reg)
        return UAM_ERR_INVALID;
    uam_cpu_fp_fold(h->cpu);   /* first, so that a flag the write clears stays clear */
    uam_machine_touch_(h->brick.machine);
    if (!a->write_reg(h->cpu, regno, val))
        return UAM_ERR_INVALID;
    uam_cpu_regs_written(h->cpu);   /* the keys, as the guest's write would leave them */
    return UAM_OK;
}

uam_status uam_hart_add_pc_hook(uam_hart *h, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    return uam_exec_add_pc_hook(h->exec, pc, fn, ctx);
}

bool uam_hart_remove_pc_hook(uam_hart *h, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    return uam_exec_remove_pc_hook(h->exec, pc, fn, ctx);
}

int uam_hart_add_exc_hook(uam_hart *h, uam_exc_hook_fn fn, void *ctx)
{
    return uam_exec_add_exc_hook(h->exec, fn, ctx);
}

void uam_hart_remove_exc_hook(uam_hart *h, int id)   { uam_exec_remove_exc_hook(h->exec, id); }

int uam_hart_add_irq_hook(uam_hart *h, uam_irq_hook_fn fn, void *ctx)
{
    return uam_exec_add_irq_hook(h->exec, fn, ctx);
}

void uam_hart_remove_irq_hook(uam_hart *h, int id)   { uam_exec_remove_irq_hook(h->exec, id); }

int uam_hart_add_cpu_observer(uam_hart *h, const uam_cpu_observer *obs)
{
    return obs ? uam_exec_add_cpu_observer(h->exec, obs) : -1;
}

void uam_hart_remove_cpu_observer(uam_hart *h, int id) { uam_exec_remove_cpu_observer(h->exec, id); }

void uam_cpu_fp_fold(uam_cpu *cpu)
{
    if (!(cpu->fp.acc | cpu->fp.last | cpu->fp.res))
        return;
    if (cpu->isa->fp_fold)
        cpu->isa->fp_fold(cpu);
    cpu->fp.acc = cpu->fp.last = cpu->fp.res = 0;
}

void uam_hart_cpu_reset(uam_hart *h)
{
    /* what F ops raised before the reset belongs to the state it replaces: dropped, not
     * folded (cpu.h, uam_cpu_fp) */
    h->cpu->fp.acc = h->cpu->fp.last = h->cpu->fp.res = 0;
    uam_bus_clear(h->exec);   /* an interrupt change held belongs to the state replaced */
    h->cpu->isa->reset(h->cpu, uam_hart_reset_pc(h));
}

uam_status uam_hart_add_pass(uam_hart *h, const uam_pass *p)  { return uam_exec_add_pass(h->exec, p); }
bool uam_hart_remove_pass(uam_hart *h, const uam_pass *p)     { return uam_exec_remove_pass(h->exec, p); }

bool uam_hart_set_jit(uam_hart *h, bool on)
{
    /* a hart placed with the stepped interpreter (stepped.h) runs on the interpreter */
    return uam_exec_set_jit(h->exec, on && !h->stepped);
}
void uam_hart_set_chain(uam_hart *h, bool on)               { h->exec->chain = on; }
void uam_hart_set_optimize(uam_hart *h, bool on)            { h->exec->optimize = on; }
void uam_hart_set_verify(uam_hart *h, bool on)              { h->exec->verify = on; }
unsigned uam_hart_trace(const uam_hart *h)                  { return h->exec->trace; }
void uam_hart_set_trace_out(uam_hart *h, FILE *out)         { h->exec->trace_out = out; }
FILE *uam_hart_trace_out(const uam_hart *h)                 { return h->exec->trace_out; }

void uam_hart_set_max_block(uam_hart *h, uint32_t n)
{
    if (n)
        h->exec->max_block_insns = n;
}

void uam_hart_get_stats(const uam_hart *h, uam_exec_stats *out) { *out = h->exec->stats; }

size_t uam_hart_history(const uam_hart *h, uam_hist_entry *out, size_t max)
{
    return uam_exec_history(h->exec, out, max);
}

void uam_hart_history_print(const uam_hart *h, FILE *out, const char *prefix)
{
    uam_exec_history_print(h->exec, out, prefix);
}

bool uam_hart_history_on(const uam_hart *h) { return h->exec->hist != NULL; }
void uam_hart_flush(uam_hart *h) { uam_exec_flush(h->exec); }

void uam_hart_skip_hooks_here(uam_hart *h)
{
    h->exec->hook_fired = true;
    h->exec->hook_fired_pc = h->cpu->pc;
    h->exec->hook_fired_icount = h->cpu->icount;
}

struct uam_cov_pass *uam_hart_cov_pass(uam_hart *h) { return h->exec->cov_pass; }

/* ---- the address space ------------------------------------------------------------- */

/* A hart's register space holds device regions only: memory and aliases are refused. */
bool uam_space_refuses_memory(const uam_space *s, const char *what, const char *name)
{
    if (!s || !s->regs_of)
        return false;
    char a[160];
    uam_log(UAM_LOG_ERROR, "machine", "%s: mapping %s %s: a register space holds device "
            "regions only", uam_brick_path(&s->brick, a, sizeof(a)), what, name ? name : "?");
    return true;
}

uam_status uam_space_map_ram(uam_space *s, const char *name, uint64_t base, uint64_t size)
{
    if (uam_space_refuses_memory(s, "RAM", name))
        return UAM_ERR_INVALID;
    return uam_bus_map_ram(s->bus, name, base, size);
}

uam_status uam_space_map_ram_ex(uam_space *s, const char *name, uint64_t base, uint64_t size,
                                const uam_map_attrs *attrs, uam_region **out)
{
    if (uam_space_refuses_memory(s, "RAM", name))
        return UAM_ERR_INVALID;
    return uam_bus_map_ram_ex(s->bus, name, base, size, attrs, out);
}

uam_status uam_space_map_rom(uam_space *s, const char *name, uint64_t base, uint64_t size,
                             const void *data, size_t len)
{
    if (uam_space_refuses_memory(s, "ROM", name))
        return UAM_ERR_INVALID;
    return uam_bus_map_rom(s->bus, name, base, size, data, len);
}

uam_status uam_space_map_alias(uam_space *s, const char *name, uint64_t base, uint64_t size,
                               const uam_region *target, uint64_t offset,
                               const uam_map_attrs *attrs)
{
    if (uam_space_refuses_memory(s, "alias", name))
        return UAM_ERR_INVALID;
    const uam_region *t = target && target->kind == UAM_REGION_ALIAS ? target->target : target;
    if (s->n_windows && t && t->kind != UAM_REGION_RAM && t->kind != UAM_REGION_ROM
        && !(attrs && attrs->disabled) && uam_world_sealed(s->brick.machine->world)
        && uam_remote_check_map(s, "an alias of a device's region as", name, base, size,
                                attrs ? attrs->prio : 0)
           != UAM_OK)
        return UAM_ERR_INVALID;
    return uam_bus_map_alias(s->bus, name, base, size, target, offset, attrs);
}

uam_status uam_space_map_shared(uam_space *s, const char *name, uint64_t base, uint64_t size,
                                uam_space *from, const char *from_name,
                                const uam_map_attrs *attrs)
{
    char a[160], b[160];
    if (!s || !from || !from_name) {
        uam_log(UAM_LOG_ERROR, "machine", "sharing a store into region %s: no %s",
                name ? name : "?", !s ? "space" : !from ? "space to share from" : "region name");
        return UAM_ERR_INVALID;
    }
    if (uam_space_refuses_memory(s, "a shared store as", name))
        return UAM_ERR_INVALID;
    if (s->brick.machine != from->brick.machine) {
        uam_log(UAM_LOG_ERROR, "machine", "%s and %s: region %s shares a store of a space of "
                "its own machine", uam_brick_path(&s->brick, a, sizeof(a)),
                uam_brick_path(&from->brick, b, sizeof(b)), name ? name : "?");
        return UAM_ERR_INVALID;
    }
    uam_region *r = uam_bus_region(from->bus, from_name);
    if (!r) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: region %s shares region %s of %s, which it does "
                "not have", uam_brick_path(&s->brick, a, sizeof(a)), name ? name : "?",
                from_name, uam_brick_path(&from->brick, b, sizeof(b)));
        return UAM_ERR_INVALID;
    }
    return uam_bus_map_shared(s->bus, name, base, size, r, attrs, NULL);
}

uam_region *uam_space_region(uam_space *s, const char *name) { return uam_bus_region(s->bus, name); }
unsigned uam_space_nregions(const uam_space *s)              { return s->bus->n_regions; }

uam_region *uam_space_region_at(uam_space *s, unsigned i)
{
    return i < s->bus->n_regions ? s->bus->regions[i] : NULL;
}

const uam_region *uam_space_find(const uam_space *s, uint64_t addr)
{
    return uam_bus_find(s->bus, addr);
}

uam_region_info uam_region_info_of(const uam_region *r)
{
    return (uam_region_info){ .name = r->name, .base = r->base, .size = r->size,
                              .kind = r->kind, .prio = r->prio, .disabled = r->disabled,
                              .dev = r->dev };
}

void uam_space_dump_map(const uam_space *s, FILE *out) { uam_bus_dump_map(s->bus, out); }

uam_status uam_space_region_peek(uam_space *s, const uam_region *r, uint64_t off, unsigned size,
                                 uint64_t *val)
{
    return uam_bus_region_peek(s->bus, r, off, size, val);
}

void uam_machine_dump_map(uam_machine *m, FILE *out)
{
    for (uint32_t i = 0; i < m->nspaces; i++) {
        if (m->nspaces > 1)
            fprintf(out, "space %s:\n", m->spaces[i]->brick.name ? m->spaces[i]->brick.name : "?");
        uam_bus_dump_map(m->spaces[i]->bus, out);
    }
}

uam_hart *uam_space_hart(const uam_space *s)
{
    const uam_machine *m = s ? s->brick.machine : NULL;
    if (!m || s->regs_of)
        return NULL;
    for (uint32_t i = 0; i < m->nharts; i++)
        if (uam_hart_space(m->harts[i]) == s)
            return m->harts[i];
    return NULL;
}

uam_hart *uam_space_reg_hart(const uam_space *s) { return s ? s->regs_of : NULL; }

uam_status uam_space_region_enable(uam_space *s, uam_region *r, bool on)
{
    if (s->n_windows && r && uam_world_sealed(s->brick.machine->world)
        && uam_remote_check_place(s, r, on, r->base, on ? "enabling" : "disabling") != UAM_OK)
        return UAM_ERR_INVALID;
    uam_machine_touch_(s->brick.machine);
    return uam_bus_region_enable(s->bus, r, on);
}

uam_status uam_space_region_move(uam_space *s, uam_region *r, uint64_t base)
{
    if (s->n_windows && r && uam_world_sealed(s->brick.machine->world)
        && uam_remote_check_place(s, r, !r->disabled, base, "moving") != UAM_OK)
        return UAM_ERR_INVALID;
    uam_machine_touch_(s->brick.machine);
    return uam_bus_region_move(s->bus, r, base);
}

void uam_space_romd_set_mode(uam_space *s, uam_region *r, bool rom)
{
    uam_machine_touch_(s->brick.machine);
    uam_bus_romd_set_mode(s->bus, r, rom);
}

uint8_t *uam_space_romd_backing(uam_region *r) { return uam_bus_romd_backing(r); }

void uam_space_romd_dirty(uam_space *s, uam_region *r, uint64_t off, uint64_t len)
{
    uam_machine_touch_(s->brick.machine);
    uam_bus_romd_dirty(s->bus, r, off, len);
}

uam_status uam_space_read(uam_space *s, uint64_t addr, unsigned size, unsigned attrs,
                          uint64_t *val)
{
    if (!(attrs & UAM_ACC_DEBUG))   /* a device's read may change it; a debug read peeks */
        uam_machine_touch_(s->brick.machine);
    return uam_bus_tool_read(s->bus, addr, size, attrs, val);
}

uam_status uam_space_write(uam_space *s, uint64_t addr, unsigned size, unsigned attrs,
                           uint64_t val)
{
    uam_machine_touch_(s->brick.machine);
    return uam_bus_tool_write(s->bus, addr, size, attrs, val);
}

uam_status uam_space_load_bytes(uam_space *s, uint64_t addr, const void *data, size_t len)
{
    uam_machine_touch_(s->brick.machine);
    return uam_bus_load_bytes(s->bus, addr, data, len);
}

uam_status uam_space_dma_read(uam_space *s, uam_device *dev, uint64_t addr, void *buf,
                              size_t len)
{
    return uam_bus_dma_read(s->bus, dev, addr, buf, len);
}

uam_status uam_space_peek_bytes(uam_space *s, uint64_t addr, void *buf, size_t len)
{
    return uam_bus_peek_bytes(s->bus, addr, buf, len);
}

uam_status uam_space_dma_write(uam_space *s, uam_device *dev, uint64_t addr, const void *buf,
                               size_t len)
{
    uam_machine_touch_(s->brick.machine);
    return uam_bus_dma_write(s->bus, dev, addr, buf, len);
}

/* Do [a, a+an) and [b, b+bn) meet in some page, by their places in a page alone? */
static bool meet_in_page(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    const uint64_t mask = UAM_PAGE_SIZE - 1;
    return an >= UAM_PAGE_SIZE || bn >= UAM_PAGE_SIZE
           || ((a - b) & mask) < bn || ((b - a) & mask) < an;
}

void uam_space_break_reservations(uam_space *s, uint64_t addr, uint64_t len)
{
    enum { GRANULE = 128 };
    if (!len)
        return;
    const uam_machine *m = s->brick.machine;
    const uint64_t first = addr & ~(uint64_t)(GRANULE - 1);
    const uint64_t n = ((addr - first) + len + GRANULE - 1) & ~(uint64_t)(GRANULE - 1);
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_reservation *r = &m->harts[i]->cpu->resv;
        if (r->valid && uam_hart_space(m->harts[i]) == s && meet_in_page(first, n, r->addr, r->size)) {
            uam_machine_touch_(s->brick.machine);
            r->valid = false;
        }
    }
}

void uam_space_set_digest(uam_space *s, bool on) { uam_bus_set_digest(s->bus, on); }
uint64_t uam_space_digest(const uam_space *s) { return s->bus->dev_digest; }
void uam_space_mark_dirty(uam_space *s, uint64_t addr, uint64_t len)
{
    uam_machine_touch_(s->brick.machine);   /* its memory was written past the bus */
    uam_bus_mark_dirty(s->bus, addr, len);
}

int uam_space_add_watch(uam_space *s, uint64_t base, uint64_t size, unsigned kinds,
                        uam_watch_fn fn, void *ctx)
{
    return uam_bus_add_watch(s->bus, base, size, kinds, fn, ctx);
}

int uam_space_add_check(uam_space *s, uint64_t base, uint64_t size, unsigned kinds,
                        uam_watch_check_fn check, void *ctx)
{
    return uam_bus_add_check(s->bus, base, size, kinds, check, ctx);
}

bool uam_space_remove_watch(uam_space *s, int id) { return uam_bus_remove_watch(s->bus, id); }

int uam_space_add_dev_observer(uam_space *s, uam_dev_access_fn fn, void *ctx)
{
    return uam_bus_add_dev_observer(s->bus, fn, ctx);
}

void uam_space_remove_dev_observer(uam_space *s, int id) { uam_bus_remove_dev_observer(s->bus, id); }

int uam_space_add_dma_observer(uam_space *s, uam_dma_access_fn fn, void *ctx)
{
    return uam_bus_add_dma_observer(s->bus, fn, ctx);
}

void uam_space_remove_dma_observer(uam_space *s, int id) { uam_bus_remove_dma_observer(s->bus, id); }

/* ---- the clock ----------------------------------------------------------------------- */

uam_status uam_clock_set_hz(uam_clock *c, uint64_t hz)
{
    uam_machine *m = c ? c->brick.machine : NULL;
    if (!c || !hz || uam_clock_is_node(c)) {
        uam_log(UAM_LOG_ERROR, "machine", "setting a clock's rate: %s", !c ? "no clock"
                : uam_clock_is_node(c) ? "a clock node's rate is its ratio (uam_clock_node_set)"
                : "a rate is at least 1 tick per second");
        return UAM_ERR_INVALID;
    }
    if (m && uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its rate: the world is %s",
                uam_machine_name(m), c->brick.name, uam_world_sealed(m->world) ? "sealed"
                : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    c->hz = hz;
    return UAM_OK;
}

uint64_t uam_clock_hz(const uam_clock *c)
{
    if (!uam_clock_is_node(c))
        return c->hz;
    uint64_t num, den;
    uam_clock_rate(c, &num, &den);
    return num / den;
}

/* The root's paths are today's; a node's count and deadlines are the scheduler's
 * conversions (sched.h). */
uint64_t uam_clock_now(const uam_clock *c)
{
    if (c->brick.machine)
        uam_machine_time_sync(c->brick.machine);
    const uint64_t now = uam_sched_now(c->sched);
    return uam_clock_is_node(c) ? uam_clock_count_at(c, now) : now;
}

void uam_clock_arm(uam_clock *c, uam_timer *t, uint64_t when)
{
    if (uam_clock_is_node(c)) {
        uam_sched_arm_on(c->sched, c, t, when);
        return;
    }
    uam_timer_arm(c->sched, t, when);
    t->clock = NULL;
}

void uam_clock_cancel(uam_clock *c, uam_timer *t) { uam_timer_cancel(c->sched, t); }

uint64_t uam_clock_next(const uam_clock *c)
{
    if (!uam_clock_is_node(c))
        return uam_sched_next(c->sched);
    uint64_t due = UINT64_MAX;
    for (const uam_timer *t = c->sched->head; t; t = t->next)
        if (t->clock == c && t->due < due)
            due = t->due;
    return due;
}
void     uam_clock_skip_to(uam_clock *c, uint64_t when)       { uam_sched_skip_to(c->sched, when); }

uam_status uam_clock_arm_passive(uam_clock *c, uam_timer *t, uint64_t period)
{
    if (!c || !t || !period || !c->brick.machine) {
        uam_log(UAM_LOG_ERROR, "machine", "arming a passive timer: %s", !c || !t ? "no clock or "
                "timer" : !period ? "a period of 0" : "a clock of no machine");
        return UAM_ERR_INVALID;
    }
    uam_sched_arm_passive(c->sched, t, uam_machine_settled(c->brick.machine), period);
    return UAM_OK;
}

void uam_clock_cancel_passive(uam_clock *c, uam_timer *t) { uam_sched_cancel_passive(c->sched, t); }

uint64_t uam_machine_settled(const uam_machine *m)
{
    if (m->nharts > 1 && m->cycle)
        return m->run.fire_floor;
    return uam_clock_now(&((uam_machine *)m)->clock);
}

uint64_t uam_clock_next_other(const uam_clock *c, const uam_timer *t)
{
    for (const uam_timer *p = c->sched->head; p; p = p->next)
        if (p != t)
            return p->when;
    return UINT64_MAX;
}
