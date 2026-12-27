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
#include "uam/machine_core.h"
#include "uam/hot.h"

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

UAM_HOT("20_cpu")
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

/*
 * A kept hart's scope state (cpu.h, dtlb_scope points at its first member). Every data-TLB
 * entry a fill noted is on one list: that of its set and of its scope (list n - 1 for scope
 * n, KEEP_L0 for scope 0), threaded through the entries by next and prev (positions;
 * KEEP_NIL ends a list), so a scoped change walks the entries of the changed scopes alone
 * and no list overflows. An entry's position is (s * 2 + a) << UAM_DTLB_BITS | its index,
 * a = 0 in the read array and 1 in the write one; its byte is its scope while it is on a
 * list and KEEP_OFF while it is on none. A list may still hold an entry that went another
 * way since (a page change, a flush of write access): its tag is UAM_DTLB_NONE, and
 * dropping it again changes nothing. Of set s, live[s] (bit l: list l) and live0[s] (list
 * KEEP_L0) mark the lists that are not empty, and held[s] counts the entries on them.
 * Emptied: every set at the first fill after a full flush (cpu->dtlb_scopes is 0 then, and
 * no entry is), a set handed to another class (uam_cpu_keep_set_flushed).
 *
 * Loose: from a fill of scope 0 into a data TLB that holds nothing, until the first fill of
 * another scope, no list is kept and cpu->dtlb_scopes stays 0 (so a fill tests nothing it
 * did not test before): every entry held is of scope 0, a scoped change drops them all,
 * and that first fill puts them on their sets' KEEP_L0 lists (keep_adopt). A hart that
 * keeps nothing (a kernel mapped non-global) so pays nothing per fill.
 */
#define KEEP_L0  64u
#define KEEP_NIL 0xFFFFu
#define KEEP_OFF 0xFFu
#define KEEP_N   (2u * UAM_DTLB_SETS * UAM_DTLB_SIZE)
typedef struct keep_state {
    uint8_t  scope[KEEP_N];
    uint16_t next[KEEP_N], prev[KEEP_N];
    uint16_t head[UAM_DTLB_SETS][KEEP_L0 + 1u];
    uint64_t live[UAM_DTLB_SETS];
    uint8_t  live0[UAM_DTLB_SETS];
    uint32_t held[UAM_DTLB_SETS];
    bool     loose;   /* the entries held are all of scope 0, and on no list */
    /* Translated code (uam_cpu_keep_stamp): a clock that moves at every scoped change,
     * and once more before one that finds xlate_gen moved by another change since the
     * last (floor: that value, floor_gen: xlate_gen then); changed[n - 1] is the clock of
     * the last change of scope n; seen_gen is xlate_gen after the last scoped change
     * (seen: there was one). */
    bool     seen;
    uint32_t seen_gen, floor_gen;
    uint64_t clock, floor;
    uint64_t changed[64];
} keep_state;

static inline keep_state *keep_of(uam_cpu *cpu)
{
    return (keep_state *)(void *)cpu->dtlb_scope;
}

/* The list of a scope: n - 1 for scope n, KEEP_L0 for scope 0 (and any byte above 64,
 * which no ISA gives: every change drops it, as scope 0). */
static inline unsigned keep_list(unsigned sc)
{
    return sc - 1u < 64u ? sc - 1u : KEEP_L0;
}

static void keep_set_empty(keep_state *k, unsigned s)
{
    memset(k->scope + s * 2u * UAM_DTLB_SIZE, KEEP_OFF, 2u * UAM_DTLB_SIZE);
    memset(k->head[s], 0xFF, sizeof(k->head[s]));
    k->live[s] = 0;
    k->live0[s] = 0;
    k->held[s] = 0;
}

uam_status uam_cpu_keep_alloc(uam_cpu *cpu)
{
    if (cpu->dtlb_scope)
        return UAM_OK;
    keep_state *k = malloc(sizeof(*k));
    if (!k)
        return UAM_ERR_NOMEM;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        keep_set_empty(k, s);
    k->loose = false;
    k->seen = false;
    k->seen_gen = k->floor_gen = 0;
    k->clock = k->floor = 0;
    memset(k->changed, 0, sizeof(k->changed));
    cpu->dtlb_scope = k->scope;
    return UAM_OK;
}

uint64_t uam_cpu_keep_stamp(const uam_cpu *cpu)
{
    const keep_state *k = (const keep_state *)(const void *)cpu->dtlb_scope;
    /* after another change the next scoped change has not seen yet: the floor it sets */
    return k->seen && cpu->xlate_gen == k->seen_gen ? k->clock : k->clock + 1u;
}

bool uam_cpu_keep_holds(const uam_cpu *cpu, unsigned sc0, unsigned sc1, uint64_t stamp,
                        uint32_t gen)
{
    const keep_state *k = (const keep_state *)(const void *)cpu->dtlb_scope;
    if (!sc0 || !k->seen || cpu->xlate_gen != k->seen_gen)
        return false;   /* xlate_gen moved by another change since the last scoped one */
    if (stamp < k->floor || (stamp == k->floor && gen != k->floor_gen))
        return false;   /* proven before another change */
    return k->changed[sc0 - 1u] <= stamp && (!sc1 || k->changed[sc1 - 1u] <= stamp);
}

void uam_cpu_keep_set_flushed(uam_cpu *cpu, unsigned s)
{
    keep_set_empty(keep_of(cpu), s);
}

static inline void keep_mark(keep_state *k, unsigned s, unsigned l, bool on)
{
    if (l == KEEP_L0)
        k->live0[s] = on;
    else if (on)
        k->live[s] |= UINT64_C(1) << l;
    else
        k->live[s] &= ~(UINT64_C(1) << l);
}

/* Leave loose: every entry held goes on its set's KEEP_L0 list. */
static void keep_adopt(uam_cpu *cpu, keep_state *k)
{
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++) {
        if (cpu->dtlb_clean & 1u << s)
            continue;
        for (unsigned a = 0; a < 2u; a++)
            for (unsigned i = 0; i < UAM_DTLB_SIZE; i++) {
                if (*uam_cpu_dtlb_ent(cpu, s, a ? UAM_DTLB_WT : UAM_DTLB_RT, i) == UAM_DTLB_NONE)
                    continue;
                const unsigned pos = (s * 2u + a) << UAM_DTLB_BITS | i, h = k->head[s][KEEP_L0];
                k->scope[pos] = 0;
                k->next[pos] = (uint16_t)h;
                k->prev[pos] = KEEP_NIL;
                if (h != KEEP_NIL)
                    k->prev[h] = (uint16_t)pos;
                k->head[s][KEEP_L0] = (uint16_t)pos;
                k->live0[s] = 1;
                k->held[s]++;
            }
    }
    k->loose = false;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        if (k->live0[s])
            cpu->dtlb_scopes = UINT64_MAX;
}

/* Put the entry a fill made on its list. */
static inline __attribute__((always_inline)) void keep_list_fill(uam_cpu *cpu, keep_state *k,
                                                                 unsigned s, bool write,
                                                                 unsigned idx, unsigned scope)
{
    const unsigned l = keep_list(scope);
    const unsigned pos = (s * 2u + (write ? 1u : 0u)) << UAM_DTLB_BITS | idx;
    const unsigned was = k->scope[pos];
    k->scope[pos] = (uint8_t)(l == KEEP_L0 ? 0u : scope);
    cpu->dtlb_scopes |= l == KEEP_L0 ? UINT64_MAX : UINT64_C(1) << l;
    if (was != KEEP_OFF) {   /* the entry this fill replaces is on a list */
        const unsigned ol = keep_list(was);
        if (ol == l)
            return;          /* the same one */
        const unsigned p = k->prev[pos], n = k->next[pos];
        if (p == KEEP_NIL)
            k->head[s][ol] = (uint16_t)n;
        else
            k->next[p] = (uint16_t)n;
        if (n != KEEP_NIL)
            k->prev[n] = (uint16_t)p;
        if (k->head[s][ol] == KEEP_NIL)
            keep_mark(k, s, ol, false);
        k->held[s]--;
    }
    const unsigned h = k->head[s][l];
    k->next[pos] = (uint16_t)h;
    k->prev[pos] = KEEP_NIL;
    if (h != KEEP_NIL)
        k->prev[h] = (uint16_t)pos;
    k->head[s][l] = (uint16_t)pos;
    keep_mark(k, s, l, true);
    k->held[s]++;
}

/* A fill when no entry is on a list (cpu->dtlb_scopes is 0): after a full flush every list
 * goes, and a fill of scope 0 starts loose; loose, a fill of scope 0 goes on no list, one
 * of another scope ends it. Apart, so the fill that finds lists pays for none of it. */
static __attribute__((noinline)) void keep_note_first(uam_cpu *cpu, keep_state *k, unsigned s,
                                                      bool write, unsigned idx, unsigned scope)
{
    const bool l0 = keep_list(scope) == KEEP_L0;
    if (k->loose) {
        if (l0)
            return;
        keep_adopt(cpu, k);
    } else {
        for (unsigned t = 0; t < UAM_DTLB_SETS; t++)
            keep_set_empty(k, t);
        if (l0) {
            k->loose = true;
            return;
        }
    }
    keep_list_fill(cpu, k, s, write, idx, scope);
}

void uam_cpu_keep_note(uam_cpu *cpu, unsigned s, bool write, unsigned idx, unsigned scope)
{
    keep_state *k = keep_of(cpu);
    if (!cpu->dtlb_scopes) {
        keep_note_first(cpu, k, s, write, idx, scope);
        return;
    }
    keep_list_fill(cpu, k, s, write, idx, scope);
}

/* Drop every entry on list l of set s; the list empties. */
static void keep_drop_list(uam_cpu *cpu, keep_state *k, unsigned s, unsigned l)
{
    uint32_t n = 0;
    for (unsigned pos = k->head[s][l]; pos != KEEP_NIL; pos = k->next[pos], n++) {
        k->scope[pos] = KEEP_OFF;
        *uam_cpu_dtlb_ent(cpu, s, pos >> UAM_DTLB_BITS & 1u ? UAM_DTLB_WT : UAM_DTLB_RT,
                          pos & (UAM_DTLB_SIZE - 1u)) = UAM_DTLB_NONE;
    }
    k->head[s][l] = KEEP_NIL;
    keep_mark(k, s, l, false);
    k->held[s] -= n;
}

void uam_cpu_xlate_changed_scopes(uam_cpu *cpu, uint64_t scopes)
{
    if (!cpu->dtlb_scope) {   /* a flushed hart */
        uam_cpu_xlate_changed(cpu);
        return;
    }
    keep_state *k = keep_of(cpu);
    if (!k->seen || cpu->xlate_gen != k->seen_gen) {   /* another change since the last */
        k->floor = ++k->clock;
        k->floor_gen = cpu->xlate_gen;
    }
    k->clock++;
    for (uint64_t w = scopes; w; w &= w - 1u)
        k->changed[__builtin_ctzll(w)] = k->clock;
    cpu->xlate_gen++;   /* code revalidates and links die (but kept blocks and links) */
    k->seen = true;
    k->seen_gen = cpu->xlate_gen;
    uam_cpu_request_exit(cpu);
    if (k->loose) {   /* every entry held is of scope 0: all go */
        for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
            if (!(cpu->dtlb_clean & 1u << s))
                uam_cpu_dtlb_flush_set(cpu, s);
        k->loose = false;
        return;
    }
    /* Nothing held in a changed scope: every entry stays, uncounted (no entry of scope 0
     * is held unless every bit is set). */
    if (cpu->dtlb_scopes != UINT64_MAX && !(cpu->dtlb_scopes & scopes))
        return;
    uint64_t held = 0, kept = 0;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++) {
        if (cpu->dtlb_clean & 1u << s)
            continue;
        for (uint64_t w = scopes & k->live[s]; w; w &= w - 1u)
            keep_drop_list(cpu, k, s, (unsigned)__builtin_ctzll(w));
        if (k->live0[s])
            keep_drop_list(cpu, k, s, KEEP_L0);
        if (!k->live[s]) {   /* nothing left in it: a flush skips it */
            cpu->dtlb_clean |= (uint8_t)(1u << s);
            cpu->dtlb_shift[s] = 0;
        }
        held |= k->live[s];
        kept += k->held[s];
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
    /* A bus-timed hart that samples its lines before an instruction's end: a rise is
     * stamped with its time (bus_timing.c). */
    uam_exec *x = ((uam_hart *)hart)->exec;
    if (__builtin_expect(level && x->bt.sample, 0))
        uam_bus_irq_stamp(x);
    /* Interrupt state changed: re-evaluate at the next instruction boundary. */
    uam_cpu_request_exit(cpu);
}

void uam_cpu_set_pc(uam_cpu *cpu, uint64_t pc)
{
    if (cpu->pc == pc)
        return;
    if (cpu->hart)   /* a debugger's, a tool's or a board's move (uam_world_snapshot_restore_changed) */
        uam_machine_touch_(cpu->hart->brick.machine);
    cpu->pc = pc;
    if (cpu->isa->pc_moved)
        cpu->isa->pc_moved(cpu);
}

void uam_cpu_regs_written(uam_cpu *cpu)
{
    if (cpu->isa->regs_written)
        cpu->isa->regs_written(cpu);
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
