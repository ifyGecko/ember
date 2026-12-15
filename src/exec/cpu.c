/*
 * cpu.c - Core services offered to ISA modules (uam/cpu.h).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/cpu.h"
#include "uam/exec.h"
#include "uam/isa.h"
#include "uam/world.h"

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

/* Drop the data-TLB entries a mapping containing vaddr may have made: in each set, those
 * of the pages that share vaddr's unit of that set's largest mapping size. Returns how
 * many it dropped (counted here, added to the statistics once by the caller). */
static uint64_t dtlb_drop(uam_cpu *cpu, uint64_t vaddr)
{
    uint64_t dropped = 0;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++) {
        if (cpu->dtlb_clean & 1u << s)
            continue;
        const unsigned sh = cpu->dtlb_shift[s] > UAM_PAGE_SHIFT ? cpu->dtlb_shift[s] : UAM_PAGE_SHIFT;
        const unsigned up = sh - UAM_PAGE_SHIFT < UAM_DTLB_BITS ? sh - UAM_PAGE_SHIFT : UAM_DTLB_BITS;
        const uint64_t unit = vaddr >> sh, first = unit << (sh - UAM_PAGE_SHIFT);
        for (uint64_t k = 0; k < (UINT64_C(1) << up); k++) {
            const unsigned i = (unsigned)(first + k) & (UAM_DTLB_SIZE - 1);
            uint64_t *rt = uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_RT, i);
            uint64_t *wt = uam_cpu_dtlb_ent(cpu, s, UAM_DTLB_WT, i);
            if (*rt != UAM_DTLB_NONE && *rt >> (sh - UAM_PAGE_SHIFT) == unit) {
                *rt = UAM_DTLB_NONE;
                dropped++;
            }
            if (*wt != UAM_DTLB_NONE && (*wt & ~UAM_DTLB_CODE) >> (sh - UAM_PAGE_SHIFT) == unit) {
                *wt = UAM_DTLB_NONE;
                dropped++;
            }
        }
    }
    return dropped;
}

void uam_cpu_xlate_changed_page(uam_cpu *cpu, uint64_t vaddr)
{
    cpu->xlate_pages++;
    cpu->xlate_page_calls++;
    cpu->dtlb_page_drops += dtlb_drop(cpu, vaddr);
    if (cpu->code_cache && !uam_tcache_code_at(cpu->code_cache, vaddr))
        return;
    cpu->xlate_page_code++;
    if (cpu->code_cache && cpu->code_cache->n_unbounded
        && !uam_tcache_code_pages_at(cpu->code_cache, vaddr))
        cpu->xlate_page_unbounded++;
    /* As uam_cpu_xlate_changed for code. Translations cached from tables in guest
     * memory (cpu->xlate_tables) are still cached elsewhere: that stays as it is. */
    cpu->xlate_gen++;
    uam_cpu_request_exit(cpu);
}

/* Scope sc (a data-TLB entry's byte) is among the changed: scope 0 and anything above 64
 * always are. */
static inline bool scope_changed(unsigned sc, uint64_t scopes)
{
    return sc - 1u >= 64u || (scopes >> (sc - 1u) & 1u);
}

void uam_cpu_xlate_changed_scopes(uam_cpu *cpu, uint64_t scopes)
{
    if (!cpu->dtlb_scope) {   /* a flushed hart */
        uam_cpu_xlate_changed(cpu);
        return;
    }
    cpu->xlate_gen++;   /* translated code revalidates and links die, as at a full change */
    uam_cpu_request_exit(cpu);
    /* Nothing held in a changed scope: every entry stays, unread and uncounted (no entry
     * of scope 0 is held unless every bit is set). */
    if (cpu->dtlb_scopes != UINT64_MAX && !(cpu->dtlb_scopes & scopes))
        return;
    uint64_t held = 0, kept = 0;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++) {
        if (cpu->dtlb_clean & 1u << s)
            continue;
        uint64_t in_set = 0;
        for (unsigned a = 0; a < 2; a++) {
            const uint8_t *sc = cpu->dtlb_scope + (s * 2u + a) * UAM_DTLB_SIZE;
            const unsigned arr = a ? UAM_DTLB_WT : UAM_DTLB_RT;
            for (unsigned i = 0; i < UAM_DTLB_SIZE; i++) {
                uint64_t *tag = uam_cpu_dtlb_ent(cpu, s, arr, i);
                if (scope_changed(sc[i], scopes))
                    *tag = UAM_DTLB_NONE;
                else if (*tag != UAM_DTLB_NONE) {
                    in_set++;
                    held |= UINT64_C(1) << (sc[i] - 1u);
                }
            }
        }
        if (!in_set) {   /* nothing left in it: a flush skips it */
            cpu->dtlb_clean |= (uint8_t)(1u << s);
            cpu->dtlb_shift[s] = 0;
        }
        kept += in_set;
    }
    cpu->dtlb_scopes = held;
    cpu->dtlb_kept += kept;
}

void uam_cpu_xlate_appeared_page(uam_cpu *cpu, uint64_t vaddr)
{
    (void)vaddr;   /* a failed fetch is not recorded by page: any such block counts */
    cpu->xlate_pages++;   /* a snapshot restore takes the page's translation away again */
    if (cpu->code_cache && !cpu->code_cache->n_unbounded)
        return;
    cpu->xlate_gen++;
    uam_cpu_request_exit(cpu);
}

void uam_cpu_irq_sink(void *hart, unsigned line, int level)
{
    uam_cpu *cpu = uam_hart_cpu(hart);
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
    uam_machine *m = cpu->hart ? uam_brick_machine(uam_hart_brick(cpu->hart)) : NULL;
    const uam_brick *b = cpu->hart ? uam_hart_brick(cpu->hart) : NULL;
    uam_log(UAM_LOG_ERROR, "fit", "%s/%s (%s) and %s: a CPU model is set before sealing",
            m ? uam_machine_name(m) : "?", b ? uam_brick_name(b) : "?",
            b ? uam_brick_type_name(b) : "?", setter);
    return UAM_ERR_SEALED;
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
