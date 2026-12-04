/*
 * cpu.c - Core services offered to ISA modules (uam/cpu.h).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/cpu.h"
#include "uam/isa.h"

/* One call round over cpu->obs: every observer with callback `cb` gets the event. */
#define OBSERVE(cpu, cb, ...) do {                                              \
        uam_subs *s_ = &(cpu)->obs;                                             \
        const uint32_t n_ = uam_subs_begin(s_);                                 \
        uam_sub e_;                                                             \
        for (uint32_t i_ = 0; i_ < n_; i_++) {                                  \
            const uam_cpu_observer *o_;                                         \
            if (uam_subs_at(s_, i_, &e_) && (o_ = e_.obj)->cb)                  \
                o_->cb(o_->ctx, (cpu), __VA_ARGS__);                            \
        }                                                                       \
        uam_subs_end(s_);                                                       \
    } while (0)

void uam_cpu_observe_sysreg_(uam_cpu *cpu, uint32_t id, bool write, uint64_t val, uam_status st)
{
    OBSERVE(cpu, sysreg, id, write, val, st);
}

void uam_cpu_observe_irq_input_(uam_cpu *cpu, unsigned line, int level)
{
    OBSERVE(cpu, irq_input, line, level);
}

void uam_cpu_observe_exception_(uam_cpu *cpu, const struct uam_exception *exc)
{
    OBSERVE(cpu, exception, exc);
}

void uam_cpu_observe_interrupt_(uam_cpu *cpu, uint64_t from_pc, uint64_t handler_pc,
                                uint64_t lines)
{
    OBSERVE(cpu, interrupt, from_pc, handler_pc, lines);
}

void uam_cpu_irq_sink(void *ctx, unsigned line, int level)
{
    uam_cpu *cpu = ctx;
    uam_cpu_observe_irq_input(cpu, line, level);
    cpu->isa->irq_input(cpu, line, level);
    /* Interrupt state changed: re-evaluate at the next instruction boundary. */
    uam_cpu_request_exit(cpu);
}

void uam_cpu_set_pc(uam_cpu *cpu, uint64_t pc)
{
    if (cpu->pc == pc)
        return;
    cpu->pc = pc;
    if (cpu->isa->pc_moved)
        cpu->isa->pc_moved(cpu);
}

uam_status uam_cpu_model_check(const uam_cpu *cpu, const char *setter)
{
    if (!cpu->model_fixed)
        return UAM_OK;
    uam_log(UAM_LOG_ERROR, "cpu", "%s on cpu%u after it ran: the CPU model must be set before "
            "the first instruction", setter, cpu->hartid);
    return UAM_ERR_INVALID;
}

uam_status uam_cpu_peek(uam_cpu *cpu, uint64_t addr, unsigned size, uint64_t *val)
{
    return uam_bus_read(cpu->bus, addr, size, UAM_ACC_LE | UAM_ACC_DEBUG, val);
}

/* Walk the <reg .../> elements of the target description: name="..." and the optional
 * regnum="..." (gdb numbers a register without one after the previous one). */
void uam_isa_reg_names(const uam_isa *isa, void (*fn)(void *ctx, const char *name, unsigned regno),
                       void *ctx)
{
    if (!isa->gdb || !isa->gdb->target_xml)
        return;
    unsigned next = 0;
    for (const char *p = strstr(isa->gdb->target_xml, "<reg "); p; p = strstr(p + 1, "<reg ")) {
        const char *end = strchr(p, '>');
        if (!end)
            break;
        char name[48] = "";
        const char *n = strstr(p, " name=\"");
        if (n && n < end) {
            n += 7;
            size_t len = strcspn(n, "\"");
            if (len < sizeof(name)) {
                memcpy(name, n, len);
                name[len] = 0;
            }
        }
        const char *r = strstr(p, " regnum=\"");
        unsigned num = r && r < end ? (unsigned)strtoul(r + 9, NULL, 0) : next;
        next = num + 1;
        if (name[0])
            fn(ctx, name, num);
    }
}

typedef struct reg_find {
    const char *name;
    unsigned    regno;
    bool        found;
} reg_find;

static void reg_match(void *ctx, const char *name, unsigned regno)
{
    reg_find *f = ctx;
    if (!f->found && !strcmp(name, f->name)) {
        f->regno = regno;
        f->found = true;
    }
}

bool uam_isa_reg_by_name(const uam_isa *isa, const char *name, unsigned *regno)
{
    reg_find f = { .name = name };
    uam_isa_reg_names(isa, reg_match, &f);
    if (f.found)
        *regno = f.regno;
    return f.found;
}
