/*
 * machine.c - Machine lifecycle, resets, and the board registry (uam/machine.h).
 *
 * The registry holds no boards of its own: linking the library does not pull
 * in any ISA or device. Programs register the boards they use.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

/* ---- the namespace ---------------------------------------------------------- */

static const uam_brick_type space_type = { .kind = UAM_KIND_SPACE, .type = "bus" };
static const uam_brick_type clock_type = { .kind = UAM_KIND_CLOCK, .type = "instruction-clock" };

const char *uam_kind_name(uam_kind kind)
{
    static const char *const names[] = {
        [UAM_KIND_MACHINE] = "machine", [UAM_KIND_HART] = "hart", [UAM_KIND_SPACE] = "space",
        [UAM_KIND_CLOCK] = "clock", [UAM_KIND_WIRE] = "wire", [UAM_KIND_DEVICE] = "device",
        [UAM_KIND_PORT] = "port", [UAM_KIND_INSTRUMENT] = "instrument",
        [UAM_KIND_RUNNER] = "runner", [UAM_KIND_BACKEND] = "backend",
    };
    return (unsigned)kind < UAM_ARRAY_LEN(names) ? names[kind] : "?";
}

static bool name_valid(const char *name)
{
    if (!name || !*name)
        return false;
    for (const char *c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '.'
              || *c == '-'))
            return false;
    return true;
}

const char *uam_machine_name(const uam_machine *m)
{
    return m->name ? m->name : "main";
}

uam_brick *uam_machine_find(uam_machine *m, const char *name)
{
    for (uam_brick *b = m->bricks; name && b; b = b->next)
        if (!strcmp(b->name, name))
            return b;
    return NULL;
}

uam_brick *uam_machine_next(uam_machine *m, uam_brick *after)
{
    return after ? after->next : m->bricks;
}

/* Put a brick at the end of the machine's list under its name, unless the name is not
 * one or is taken (logged, naming both bricks). */
static uam_status place(uam_machine *m, uam_brick *b)
{
    const char *type = b->type->type ? b->type->type : "?";
    if (!name_valid(b->name)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing %s %s \"%s\" in %s: a name is [a-z0-9_.-]+",
                uam_kind_name(b->type->kind), type, b->name ? b->name : "", uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    const uam_brick *o = uam_machine_find(m, b->name);
    if (o) {
        uam_log(UAM_LOG_ERROR, "machine", "placing %s %s \"%s\" in %s: the name is taken by %s %s",
                uam_kind_name(b->type->kind), type, b->name, uam_machine_name(m),
                uam_kind_name(o->type->kind), o->type->type ? o->type->type : "?");
        return UAM_ERR_EXISTS;
    }
    b->machine = m;
    b->next = NULL;
    if (m->bricks_last)
        m->bricks_last->next = b;
    else
        m->bricks = b;
    m->bricks_last = b;
    return UAM_OK;
}

/* The brick of processor `cpu` with executor `x`, named hart<i>: allocated, placed and
 * added to m->harts[i] (which has room). */
static uam_status place_hart(uam_machine *m, unsigned i, uam_cpu *cpu, uam_exec *x)
{
    uam_hart *h = calloc(1, sizeof(*h));
    if (!h)
        return UAM_ERR_NOMEM;
    h->type = (uam_brick_type){ .kind = UAM_KIND_HART, .type = cpu->isa->name };
    snprintf(h->name, sizeof(h->name), "hart%u", i);
    h->brick.type = &h->type;
    h->brick.name = h->name;
    h->cpu = cpu;
    h->exec = x;
    uam_status st = place(m, &h->brick);
    if (st != UAM_OK) {
        free(h);
        return st;
    }
    cpu->hart = h;
    m->harts[i] = h;
    return UAM_OK;
}

/* Scheduler kick: a timer was armed earlier than the current deadline; the
 * processor running now must leave its block. */
static void sched_kick(void *ctx)
{
    uam_exec *x = ctx;
    uam_cpu_request_exit(x->running ? x->running : x->cpu);
}

/* Executor reset handler: runs between instructions inside uam_exec_run. */
static void machine_do_reset(void *ctx, uam_reset_kind kind)
{
    uam_machine *m = ctx;
    if (m->on_reset)
        m->on_reset(m, kind, m->on_reset_ctx);
    if (kind == UAM_RESET_SYSTEM) {
        uam_machine_reset(m, m->reset_pc);
    } else {
        m->cpu.isa->reset(&m->cpu, m->reset_pc);
        for (uint32_t i = 0; i < m->n_aps; i++)
            m->aps[i]->isa->reset(m->aps[i], m->reset_pc);
    }
}

void uam_machine_reset_sink(void *ctx, unsigned input, int level)
{
    uam_machine *m = ctx;
    if (level)
        uam_exec_request_reset(&m->exec, input == UAM_RESET_CPU ? UAM_RESET_CPU : UAM_RESET_SYSTEM);
}

/* ---- ABI handshake ------------------------------------------------------ */

bool uam_abi_check(const uam_abi_layout *caller, const char *entry)
{
    static const char *const names[] = { "uam_machine", "uam_exec", "uam_cpu", "uam_bus",
                                         "uam_sched", "uam_timer", "uam_device", "uam_chardev",
                                         "uam_netdev", "uam_board", "uam_board_config" };
    const uam_abi_layout *lib = UAM_ABI_LAYOUT;
    if (caller->version != lib->version || caller->self != lib->self) {
        uam_log(UAM_LOG_ERROR, "abi", "%s: caller compiled against UAM ABI %u, library is ABI %u; "
                "rebuild one against the other's headers", entry, (unsigned)caller->version,
                (unsigned)lib->version);
        return false;
    }
    const uint32_t *got = &caller->machine, *want = &lib->machine;
    bool ok = true;
    for (size_t i = 0; i < UAM_ARRAY_LEN(names); i++) {
        if (got[i] != want[i]) {
            uam_log(UAM_LOG_ERROR, "abi", "%s: sizeof(%s) is %u in the caller, %u in the library",
                    entry, names[i], (unsigned)got[i], (unsigned)want[i]);
            ok = false;
        }
    }
    if (!ok)
        uam_log(UAM_LOG_ERROR, "abi", "%s: the caller and libuam were built from different UAM "
                "headers (same ABI version %u); rebuild both from one tree", entry,
                (unsigned)lib->version);
    return ok;
}

static void abi_require(const uam_abi_layout *caller, const char *entry)
{
    /* Nothing has touched the caller's structs yet: a plain error exit is safe. */
    if (!uam_abi_check(caller, entry))
        exit(UAM_ABI_EXIT_STATUS);
}

uam_status uam_machine_init_abi(uam_machine *m, const uam_isa *isa, const uam_abi_layout *abi)
{
    abi_require(abi, "uam_machine_init");
    memset(m, 0, sizeof(*m));
    m->name = "main";
    uam_bus_init(&m->bus);

    m->cpu.isa = isa;
    m->cpu.bus = &m->bus;
    m->cpu.regfile_size = isa->regfile_size;
    m->cpu.next_hart = &m->cpu;
    m->cpu.regfile = calloc(1, isa->regfile_size);
    if (!m->cpu.regfile)
        return UAM_ERR_NOMEM;
    uam_status st = isa->init(&m->cpu);
    if (st != UAM_OK)
        return st;

    uam_sched_init(&m->sched, &m->cpu.icount);
    uam_sched_set_kick(&m->sched, sched_kick, &m->exec);
    m->cpu.sched = &m->sched;
    st = uam_exec_init(&m->exec, &m->cpu, &m->sched);
    if (st != UAM_OK)
        return st;
    uam_exec_set_reset_handler(&m->exec, machine_do_reset, m);

    /* The machine's own bricks: processor 0, the address space, the clock. */
    if (!(m->harts = calloc(1, sizeof(*m->harts))))
        return UAM_ERR_NOMEM;
    if ((st = place_hart(m, 0, &m->cpu, &m->exec)) != UAM_OK)
        return st;
    m->space = (uam_space){ .brick = { .type = &space_type, .name = "bus" }, .bus = &m->bus };
    m->clock = (uam_clock){ .brick = { .type = &clock_type, .name = "clock" }, .sched = &m->sched };
    if ((st = place(m, &m->space.brick)) != UAM_OK || (st = place(m, &m->clock.brick)) != UAM_OK)
        return st;
    return UAM_OK;
}

void uam_machine_guards_fini(uam_machine *m);   /* guard.c */
uam_status uam_machine_frames_add_cpu(uam_machine *m, uam_frame_state **out);   /* frames.c */
void uam_machine_frames_fini(uam_machine *m);   /* frames.c */
void uam_machine_uninit_fini(uam_machine *m);   /* uninit.c */
void uam_machine_heaps_fini(uam_machine *m);    /* heap.c */

void uam_machine_fini(uam_machine *m)
{
    if (!m->cpu.isa)        /* zeroed and never initialized: a board that failed early */
        return;
    const uint32_t n_harts = m->n_aps + 1;
    /* Nothing fires any more. Disarm every timer while its owner is still there,
     * so that an owner outside the machine (a link node, a host backend) can
     * let go of its own afterwards without walking a list of freed ones. */
    uam_sched_cancel_all(&m->sched);
    uam_machine_guards_fini(m);
    uam_machine_frames_fini(m);
    uam_machine_uninit_fini(m);
    if (m->board_fini)
        m->board_fini(m);
    m->board_fini = NULL;
    uam_machine_heaps_fini(m);
    if (m->monitor_offers_fini)
        m->monitor_offers_fini(m);
    uam_exec_fini(&m->exec);
    for (uint32_t i = 0; i < m->n_aps; i++) {
        uam_exec_fini(m->ap_execs[i]);
        free(m->ap_execs[i]);
        if (m->aps[i]->isa_state)
            m->aps[i]->isa->fini(m->aps[i]);
        free(m->aps[i]->regfile);
        free(m->aps[i]);
    }
    free(m->aps);
    free(m->ap_execs);
    free(m->snap_devs);
    free(m->all_execs);
    free(m->ap_cov);
    m->ap_cov = NULL;
    m->aps = NULL;
    m->ap_execs = m->all_execs = NULL;
    m->n_aps = 0;
    m->exec.smp = NULL;
    m->exec.n_smp = 0;
    /* A brick without a destroy op is owned by another one (a second register view
     * inside its parent's allocation; the machine's own harts, space and clock), which
     * may be anywhere in the list: take those out first, so that no destroy frees a node
     * this walk has yet to read. */
    for (uam_brick **pp = &m->bricks; *pp;) {
        if ((*pp)->type->destroy)
            pp = &(*pp)->next;
        else
            *pp = (*pp)->next;
    }
    uam_brick *b = m->bricks;
    while (b) {
        uam_brick *n = b->next;
        b->type->destroy(b);
        b = n;
    }
    m->bricks = m->bricks_last = NULL;
    m->devices_gen++;
    for (uint32_t i = 0; m->harts && i < n_harts; i++)
        free(m->harts[i]);
    free(m->harts);
    m->harts = NULL;
    for (uint32_t i = 0; i < m->n_state_parts; i++)
        free(m->state_parts[i].name);
    free(m->state_parts);
    m->state_parts = NULL;
    m->n_state_parts = m->cap_state_parts = 0;
    for (uint32_t i = 0; i < m->n_inputs; i++)
        free(m->inputs[i].name);
    free(m->inputs);
    m->inputs = NULL;
    m->n_inputs = m->cap_inputs = 0;
    for (uint32_t i = 0; i < 2 * m->n_unrestorable; i++)
        free(m->unrestorable[i]);
    free(m->unrestorable);
    m->unrestorable = NULL;
    m->n_unrestorable = 0;
    if (m->cpu.isa && m->cpu.isa_state)
        m->cpu.isa->fini(&m->cpu);
    free(m->cpu.regfile);
    m->cpu.regfile = NULL;
    uam_bus_fini(&m->bus);
}

uam_machine *uam_machine_new(void) { return calloc(1, sizeof(uam_machine)); }

void uam_machine_free(uam_machine *m)
{
    if (m) {
        uam_machine_fini(m);
        free(m);
    }
}

uam_status uam_machine_note_unrestorable(uam_machine *m, const char *what, const char *remedy)
{
    if (!what || !remedy)
        return UAM_ERR_INVALID;
    char **n = realloc(m->unrestorable, sizeof(*n) * 2 * (m->n_unrestorable + 1));
    if (!n)
        return UAM_ERR_NOMEM;
    m->unrestorable = n;
    char *w = strdup(what), *r = strdup(remedy);
    if (!w || !r) {
        free(w);
        free(r);
        return UAM_ERR_NOMEM;
    }
    n[2 * m->n_unrestorable] = w;
    n[2 * m->n_unrestorable + 1] = r;
    m->n_unrestorable++;
    return UAM_OK;
}

uint32_t uam_machine_n_unrestorable(const uam_machine *m) { return m->n_unrestorable; }

const char *uam_machine_unrestorable(const uam_machine *m, uint32_t i, const char **remedy)
{
    if (i >= m->n_unrestorable)
        return NULL;
    if (remedy)
        *remedy = m->unrestorable[2 * i + 1];
    return m->unrestorable[2 * i];
}

uam_status uam_machine_add_input(uam_machine *m, const char *name, uam_input_fn fn, void *ctx)
{
    if (!name || !fn || uam_machine_find_input(m, name))
        return UAM_ERR_INVALID;
    if (m->n_inputs == m->cap_inputs) {
        uint32_t ncap = m->cap_inputs ? m->cap_inputs * 2 : 4;
        uam_machine_input *ni = realloc(m->inputs, sizeof(*ni) * ncap);
        if (!ni)
            return UAM_ERR_NOMEM;
        m->inputs = ni;
        m->cap_inputs = ncap;
    }
    char *nm = strdup(name);
    if (!nm)
        return UAM_ERR_NOMEM;
    m->inputs[m->n_inputs++] = (uam_machine_input){ .name = nm, .fn = fn, .ctx = ctx };
    return UAM_OK;
}

uam_status uam_machine_set_input_fixup(uam_machine *m, const char *name, uam_input_fixup_fn fn,
                                       void *ctx)
{
    for (uint32_t i = 0; i < m->n_inputs; i++) {
        if (!strcmp(m->inputs[i].name, name)) {
            m->inputs[i].fixup = fn;
            m->inputs[i].fixup_ctx = ctx;
            return UAM_OK;
        }
    }
    return UAM_ERR_INVALID;
}

const uam_machine_input *uam_machine_find_input(const uam_machine *m, const char *name)
{
    for (uint32_t i = 0; i < m->n_inputs; i++)
        if (!strcmp(m->inputs[i].name, name))
            return &m->inputs[i];
    return NULL;
}

uint32_t uam_machine_ninputs(const uam_machine *m) { return m->n_inputs; }

const uam_machine_input *uam_machine_input_at(const uam_machine *m, uint32_t i)
{
    return i < m->n_inputs ? &m->inputs[i] : NULL;
}

uam_status uam_machine_add_device_abi(uam_machine *m, uam_device *dev, const uam_abi_layout *abi)
{
    abi_require(abi, "uam_machine_add_device");
    if (!dev)
        return UAM_ERR_INVALID;
    if (dev->brick.type->kind != UAM_KIND_DEVICE) {
        const uam_brick_type *t = dev->brick.type;
        uam_log(UAM_LOG_ERROR, "machine", "placing \"%s\" (%s) as a device: its type is of kind %s",
                dev->brick.name ? dev->brick.name : "", t->type ? t->type : "?",
                uam_kind_name(t->kind));
        return UAM_ERR_INVALID;
    }
    /* Appended, so devices reset in creation order. */
    uam_status st = place(m, &dev->brick);
    if (st == UAM_OK)
        m->devices_gen++;
    return st;
}

void uam_machine_reset(uam_machine *m, uint64_t entry)
{
    m->reset_pc = entry;
    if (!m->exec.running) {
        /* A reset from the host starts the interleaving afresh (one requested
         * by the guest happens inside a slice, which carries on). */
        m->exec.slice_cpu = 0;
        m->exec.slice_left = 0;
        m->exec.round_ran = false;
    }
    for (uam_brick *b = m->bricks; b; b = b->next)
        if (b->type->reset)
            b->type->reset(b, UAM_RESET_SYSTEM);
    m->cpu.isa->reset(&m->cpu, entry);
    for (uint32_t i = 0; i < m->n_aps; i++)
        m->aps[i]->isa->reset(m->aps[i], entry);
}

/* Coverage for processors added to a machine whose processor 0 counts: each its own copy
 * of processor 0's state, as uam_machine_set_coverage makes them (ap_cov holds one per
 * other processor whenever it is not NULL). */
static uam_status cov_grow(uam_machine *m, uint32_t n)
{
    if (!m->ap_cov && !m->exec.cpu->cov)
        return UAM_OK;
    /* The processors counting into their copy here follow it when it moves. */
    const uintptr_t old = (uintptr_t)m->ap_cov;
    uam_cov_state *nc = realloc(m->ap_cov, sizeof(*nc) * n);
    if (!nc)
        return UAM_ERR_NOMEM;
    if (!old)
        memset(nc, 0, sizeof(*nc) * m->n_aps);
    m->ap_cov = nc;
    for (uint32_t i = 0; old && i < m->n_aps; i++)
        if ((uintptr_t)m->aps[i]->cov == old + i * sizeof(*nc))
            m->aps[i]->cov = &m->ap_cov[i];
    for (uint32_t i = m->n_aps; i < n; i++) {
        memset(&m->ap_cov[i], 0, sizeof(m->ap_cov[i]));
        if (!m->exec.cpu->cov)
            continue;
        m->ap_cov[i] = *m->exec.cpu->cov;
        uam_cov_reset_prev(&m->ap_cov[i]);
        m->ap_cov[i].last_pc = UAM_COV_NO_PC;
    }
    return UAM_OK;
}

uam_status uam_machine_add_cpus(uam_machine *m, unsigned count)
{
    if (!count)
        return UAM_OK;
    const uint32_t first = m->n_aps;
    const bool was_single = m->exec.n_smp <= 1;
    uint32_t n = m->n_aps + count;
    uam_cpu **aps = realloc(m->aps, sizeof(*aps) * n);
    if (aps)
        m->aps = aps;
    uam_exec **xs = realloc(m->ap_execs, sizeof(*xs) * n);
    if (xs)
        m->ap_execs = xs;
    uam_exec **all = realloc(m->all_execs, sizeof(*all) * (n + 1));
    if (all)
        m->all_execs = all;
    uam_hart **harts = realloc(m->harts, sizeof(*harts) * (n + 1));
    if (harts) {
        m->harts = harts;
        memset(&harts[m->n_aps + 1], 0, sizeof(*harts) * count);
    }
    if (!aps || !xs || !all || !harts || cov_grow(m, n) != UAM_OK)
        return UAM_ERR_NOMEM;
    const uam_isa *isa = m->cpu.isa;
    while (m->n_aps < n) {
        uam_cpu *cpu = calloc(1, sizeof(*cpu));
        uam_exec *x = calloc(1, sizeof(*x));
        if (!cpu || !x || !(cpu->regfile = calloc(1, isa->regfile_size))) {
            if (cpu) free(cpu->regfile);
            free(cpu);
            free(x);
            return UAM_ERR_NOMEM;
        }
        cpu->isa = isa;
        cpu->bus = &m->bus;
        cpu->sched = &m->sched;
        cpu->regfile_size = isa->regfile_size;
        cpu->hartid = m->n_aps + 1;
        uam_status st = isa->init(cpu);
        if (st == UAM_OK)
            st = uam_exec_init(x, cpu, &m->sched);
        if (st == UAM_OK && (st = place_hart(m, m->n_aps + 1, cpu, x)) != UAM_OK)
            uam_exec_fini(x);
        if (st != UAM_OK) {
            if (cpu->isa_state) isa->fini(cpu);
            free(cpu->regfile);
            free(cpu);
            free(x);
            return st;
        }
        x->ctl = &m->exec;
        cpu->next_hart = &m->cpu;   /* the last processor of the ring */
        (m->n_aps ? m->aps[m->n_aps - 1] : &m->cpu)->next_hart = cpu;
        m->aps[m->n_aps] = cpu;
        m->ap_execs[m->n_aps] = x;
        m->n_aps++;
    }
    m->all_execs[0] = &m->exec;
    for (uint32_t i = 0; i < m->n_aps; i++)
        m->all_execs[i + 1] = m->ap_execs[i];
    m->exec.smp = m->all_execs;
    m->exec.n_smp = m->n_aps + 1;
    /* The new processors have processor 0's instruments and settings, whenever they are
     * added. */
    uam_status st = UAM_OK;
    for (uint32_t i = first; i < m->n_aps && st == UAM_OK; i++) {
        uam_frame_state *fs = NULL;
        if ((st = uam_machine_frames_add_cpu(m, &fs)) == UAM_OK)
            st = uam_exec_inherit(m->ap_execs[i], &m->exec, m->exec.cpu->cov ? &m->ap_cov[i] : NULL,
                                  fs);
    }
    /* Added during a run of a single processor: that run goes on interleaving them all. */
    if (was_single && m->exec.in_run) {
        m->exec.smp_resync = true;
        uam_cpu_request_exit(&m->cpu);
    }
    return st;
}

unsigned uam_machine_ncpus(const uam_machine *m) { return m->n_aps + 1; }

/* ---- what a board sets --------------------------------------------------------- */

void uam_machine_set_board_name(uam_machine *m, const char *name) { m->board_name = name; }
const char *uam_machine_board_name(const uam_machine *m)          { return m->board_name; }
void uam_machine_set_reset_pc(uam_machine *m, uint64_t pc)        { m->reset_pc = pc; }
uint64_t uam_machine_reset_pc(const uam_machine *m)               { return m->reset_pc; }

void uam_machine_set_reset_hook(uam_machine *m, uam_machine_reset_hook fn, void *ctx)
{
    m->on_reset = fn;
    m->on_reset_ctx = ctx;
}

void uam_machine_set_board_data(uam_machine *m, void *data, uam_board_fini_fn fini)
{
    m->board_data = data;
    m->board_fini = fini;
}

void *uam_machine_board_data(const uam_machine *m) { return m->board_data; }
uam_board_fini_fn uam_machine_board_fini(const uam_machine *m) { return m->board_fini; }
void *uam_machine_monitor_offers(const uam_machine *m) { return m->monitor_offers; }

void uam_machine_set_monitor_offers(uam_machine *m, void *offers, uam_board_fini_fn fini)
{
    m->monitor_offers = offers;
    m->monitor_offers_fini = fini;
}

uam_machine_reset_hook uam_machine_get_reset_hook(const uam_machine *m, void **ctx)
{
    if (ctx)
        *ctx = m->on_reset_ctx;
    return m->on_reset;
}

/* ---- running: processor 0's executor controls the run ------------------------------ */

uam_stop_reason uam_machine_run(uam_machine *m, uint64_t max_insns)
{
    return uam_exec_run(&m->exec, max_insns);
}

void uam_machine_stop(uam_machine *m, int64_t status)        { uam_exec_stop(&m->exec, status); }
int64_t uam_machine_stop_status(const uam_machine *m)         { return m->exec.stop_status; }
bool uam_machine_stop_pending(const uam_machine *m)           { return m->exec.stop_request; }
void uam_machine_cancel_stop(uam_machine *m)                  { m->exec.stop_request = false; }
void uam_machine_set_stop_status(uam_machine *m, int64_t status) { m->exec.stop_status = status; }
void uam_machine_request_stop(uam_machine *m)                 { m->exec.stop_request = true; }
void uam_machine_set_max_time(uam_machine *m, uint64_t tick)  { m->exec.max_time = tick; }
uint64_t uam_machine_max_time(const uam_machine *m)           { return m->exec.max_time; }
void uam_machine_set_max_stall(uam_machine *m, uint64_t rounds) { m->exec.max_stall = rounds; }

void uam_machine_stop_at_fault(uam_machine *m, uam_stop_reason why)
{
    uam_exec_request_stop_at_fault(uam_machine_exec(m, uam_machine_current_cpu(m)), NULL, why);
}

uam_cpu *uam_machine_cpu(uam_machine *m, unsigned i)
{
    return i == 0 ? &m->cpu : i <= m->n_aps ? m->aps[i - 1] : NULL;
}

uam_exec *uam_machine_exec(uam_machine *m, unsigned i)
{
    return i == 0 ? &m->exec : i <= m->n_aps ? m->ap_execs[i - 1] : NULL;
}

unsigned uam_machine_current_cpu(void *ctx)
{
    uam_machine *m = ctx;
    return m->exec.running ? m->exec.running->hartid : 0;
}

void uam_machine_set_quantum(uam_machine *m, uint32_t insns)
{
    m->exec.quantum = insns;
}

/* ---- observers on every processor --------------------------------------- */

uam_status uam_machine_add_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    for (uint32_t i = 0; i <= m->n_aps; i++) {
        uam_status st = uam_exec_add_pc_hook(uam_machine_exec(m, i), pc, fn, ctx);
        if (st != UAM_OK) {
            while (i--)
                uam_exec_remove_pc_hook(uam_machine_exec(m, i), pc, fn, ctx);
            return st;
        }
    }
    return UAM_OK;
}

bool uam_machine_remove_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    bool any = false;
    for (uint32_t i = 0; i <= m->n_aps; i++)
        any |= uam_exec_remove_pc_hook(uam_machine_exec(m, i), pc, fn, ctx);
    return any;
}

/* The list of one kind on processor i: exception hooks, interrupt hooks, cpu observers. */
typedef enum { SUBS_EXC, SUBS_IRQ, SUBS_CPU } subs_kind;

static uam_subs *machine_subs(uam_machine *m, unsigned i, subs_kind k)
{
    uam_exec *x = uam_machine_exec(m, i);
    return k == SUBS_EXC ? &x->exc_hooks : k == SUBS_IRQ ? &x->irq_hooks : &x->cpu->obs;
}

/* One subscription on every processor, under one id: the first id no processor's list
 * has handed out, so it is free on all of them. */
static int machine_add(uam_machine *m, subs_kind k, uam_sub_fn fn, const void *obj, void *ctx)
{
    int id = 0;
    for (uint32_t i = 0; i <= m->n_aps; i++)
        if (machine_subs(m, i, k)->next_id > id)
            id = machine_subs(m, i, k)->next_id;
    for (uint32_t i = 0; i <= m->n_aps; i++) {
        if (uam_subs_add_id(machine_subs(m, i, k), id, fn, obj, ctx) < 0) {
            while (i--)
                uam_subs_remove(machine_subs(m, i, k), id);
            return -1;
        }
    }
    return id;
}

static void machine_remove(uam_machine *m, subs_kind k, int id)
{
    for (uint32_t i = 0; i <= m->n_aps; i++)
        uam_subs_remove(machine_subs(m, i, k), id);
}

int uam_machine_add_exc_hook(uam_machine *m, uam_exc_hook_fn fn, void *ctx)
{
    return fn ? machine_add(m, SUBS_EXC, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_exc_hook(uam_machine *m, int id)
{
    machine_remove(m, SUBS_EXC, id);
}

int uam_machine_add_irq_hook(uam_machine *m, uam_irq_hook_fn fn, void *ctx)
{
    return fn ? machine_add(m, SUBS_IRQ, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_irq_hook(uam_machine *m, int id)
{
    machine_remove(m, SUBS_IRQ, id);
}

int uam_machine_add_cpu_observer(uam_machine *m, const uam_cpu_observer *obs)
{
    return obs ? machine_add(m, SUBS_CPU, NULL, obs, NULL) : -1;
}

void uam_machine_remove_cpu_observer(uam_machine *m, int id)
{
    machine_remove(m, SUBS_CPU, id);
}

uam_status uam_machine_set_history(uam_machine *m, uint32_t n)
{
    for (uint32_t i = 0; i <= m->n_aps; i++) {
        uam_status st = uam_exec_set_history(uam_machine_exec(m, i), n);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}

void uam_machine_history_clear(uam_machine *m)
{
    for (uint32_t i = 0; i <= m->n_aps; i++)
        uam_exec_history_clear(uam_machine_exec(m, i));
}

uam_status uam_machine_add_pass(uam_machine *m, const uam_pass *p)
{
    for (uint32_t i = 0; i <= m->n_aps; i++) {
        uam_status st = uam_exec_add_pass(uam_machine_exec(m, i), p);
        if (st != UAM_OK) {
            while (i--)
                uam_exec_remove_pass(uam_machine_exec(m, i), p);
            return st;
        }
    }
    return UAM_OK;
}

bool uam_machine_remove_pass(uam_machine *m, const uam_pass *p)
{
    bool any = false;
    for (uint32_t i = 0; i <= m->n_aps; i++)
        any |= uam_exec_remove_pass(uam_machine_exec(m, i), p);
    return any;
}

/* Coverage off everywhere; with `state`, the other processors' copies of it. */
static uam_status cov_prepare(uam_machine *m, const uam_cov_state *state)
{
    for (uint32_t i = 0; i <= m->n_aps; i++)
        uam_exec_set_coverage(uam_machine_exec(m, i), NULL, 0, NULL, NULL, 0);
    if (!state || !m->n_aps)
        return UAM_OK;
    if (!m->ap_cov && !(m->ap_cov = calloc(m->n_aps, sizeof(*m->ap_cov))))
        return UAM_ERR_NOMEM;
    for (uint32_t i = 0; i < m->n_aps; i++) {
        m->ap_cov[i] = *state;
        uam_cov_reset_prev(&m->ap_cov[i]);
        m->ap_cov[i].last_pc = UAM_COV_NO_PC;
    }
    return UAM_OK;
}

uam_status uam_machine_set_coverage(uam_machine *m, const uam_cov_site *sites, size_t n,
                                    uam_cov_state *state, char *err, size_t errlen)
{
    uam_status st = cov_prepare(m, sites && n ? state : NULL);
    if (st == UAM_OK)
        st = uam_exec_set_coverage(&m->exec, sites, n, state, err, errlen);
    for (uint32_t i = 0; st == UAM_OK && i < m->n_aps && sites && n && state; i++)
        st = uam_exec_set_coverage(m->ap_execs[i], sites, n, &m->ap_cov[i], err, errlen);
    if (st != UAM_OK)
        cov_prepare(m, NULL);
    return st;
}

uam_status uam_machine_set_block_coverage(uam_machine *m, uam_cov_state *state)
{
    uam_status st = cov_prepare(m, state);
    if (st == UAM_OK)
        st = uam_exec_set_block_coverage(&m->exec, state);
    for (uint32_t i = 0; st == UAM_OK && i < m->n_aps && state; i++)
        st = uam_exec_set_block_coverage(m->ap_execs[i], &m->ap_cov[i]);
    if (st != UAM_OK)
        cov_prepare(m, NULL);
    return st;
}

uam_status uam_machine_set_block_coverage_ex(uam_machine *m, uam_cov_state *state,
                                            const uam_cov_block_opts *o)
{
    if (state)
        state->contexts = o->contexts;   /* before the processors' copies are made */
    uam_status st = cov_prepare(m, state);
    if (st == UAM_OK)
        st = uam_exec_set_block_coverage_ex(&m->exec, state, o);
    for (uint32_t i = 0; st == UAM_OK && i < m->n_aps && state; i++)
        st = uam_exec_set_block_coverage_ex(m->ap_execs[i], &m->ap_cov[i], o);
    if (st != UAM_OK)
        cov_prepare(m, NULL);
    return st;
}

uam_status uam_machine_set_cmp(uam_machine *m, uam_cmp_state *s)
{
    uam_status st = UAM_OK;
    for (uint32_t i = 0; i <= m->n_aps && st == UAM_OK; i++)
        st = uam_exec_set_cmp(uam_machine_exec(m, i), s);
    if (st != UAM_OK)
        for (uint32_t i = 0; i <= m->n_aps; i++)
            uam_exec_set_cmp(uam_machine_exec(m, i), NULL);
    return st;
}

void uam_machine_cmp_attach(uam_machine *m, bool on)
{
    for (uint32_t i = 0; i <= m->n_aps; i++)
        uam_exec_cmp_attach(uam_machine_exec(m, i), on);
}

uam_cov_state *uam_machine_cov_state(uam_machine *m, unsigned i)
{
    uam_cpu *cpu = uam_machine_cpu(m, i);
    return cpu ? cpu->cov : NULL;
}

void uam_machine_get_stats(const uam_machine *m, uam_exec_stats *out)
{
    *out = m->exec.stats;
    for (uint32_t i = 0; i < m->n_aps; i++) {
        const uam_exec_stats *s = &m->ap_execs[i]->stats;
        out->blocks_translated += s->blocks_translated;
        out->blocks_executed += s->blocks_executed;
        out->exceptions += s->exceptions;
        out->interrupts += s->interrupts;
        out->idle_ticks += s->idle_ticks;
        out->resets += s->resets;
        out->hooks += s->hooks;
        out->blocks_native += s->blocks_native;
        out->blocks_compiled += s->blocks_compiled;
        out->blocks_interp += s->blocks_interp;
        out->blocks_chained += s->blocks_chained;
        out->translate_ns += s->translate_ns;
        out->ir_ops_lifted += s->ir_ops_lifted;
        out->ir_ops_final += s->ir_ops_final;
        out->code_bytes += s->code_bytes;
        out->jit_eval_calls += s->jit_eval_calls;
        out->jit_load_calls += s->jit_load_calls;
        out->jit_store_calls += s->jit_store_calls;
        out->jit_dtlb_fills += s->jit_dtlb_fills;
        out->jit_epochs += s->jit_epochs;
    }
    /* The counters kept elsewhere than in the executor's stats. */
    out->blocks_dropped = out->dtlb_flushes = out->xlate_changes = 0;
    for (uint32_t i = 0; i <= m->n_aps; i++) {
        const uam_exec *x = i ? m->ap_execs[i - 1] : &m->exec;
        out->blocks_dropped += x->tc.dropped;
        out->dtlb_flushes += x->cpu->dtlb_flushes;
        out->xlate_changes += x->cpu->xlate_gen;
    }
}

uint64_t uam_machine_icount(const uam_machine *m)
{
    uint64_t n = m->cpu.icount;
    for (uint32_t i = 0; i < m->n_aps; i++)
        n += m->aps[i]->icount;
    return n;
}

uam_status uam_machine_add_state(uam_machine *m, const char *name, uam_state_save_fn save,
                                 uam_state_restore_fn restore, void *ctx)
{
    if (!name || !*name || !save || !restore)
        return UAM_ERR_INVALID;
    for (uint32_t i = 0; i < m->n_state_parts; i++)
        if (strcmp(m->state_parts[i].name, name) == 0)
            return UAM_ERR_INVALID;
    if (m->n_state_parts == m->cap_state_parts) {
        uint32_t ncap = m->cap_state_parts ? m->cap_state_parts * 2 : 4;
        uam_state_part *np = realloc(m->state_parts, sizeof(*np) * ncap);
        if (!np)
            return UAM_ERR_NOMEM;
        m->state_parts = np;
        m->cap_state_parts = ncap;
    }
    char *copy = strdup(name);
    if (!copy)
        return UAM_ERR_NOMEM;
    m->state_parts[m->n_state_parts++] = (uam_state_part){ copy, save, restore, ctx };
    return UAM_OK;
}

bool uam_machine_remove_state(uam_machine *m, const char *name)
{
    for (uint32_t i = 0; i < m->n_state_parts; i++) {
        if (strcmp(m->state_parts[i].name, name))
            continue;
        free(m->state_parts[i].name);
        memmove(&m->state_parts[i], &m->state_parts[i + 1],
                sizeof(*m->state_parts) * (m->n_state_parts - i - 1));
        m->n_state_parts--;
        return true;
    }
    return false;
}

void uam_machine_stop_cb(void *ctx, int64_t status)
{
    uam_machine *m = ctx;
    uam_exec_stop(&m->exec, status);
}

/* ---- board configuration ----------------------------------------------- */

const char *uam_board_config_option(const uam_board_config *cfg, const char *key)
{
    const char *v = NULL;
    for (size_t i = 0; cfg && i < cfg->n_options; i++)
        if (strcmp(cfg->options[i].key, key) == 0) {
            v = cfg->options[i].value;
            if (cfg->option_read)
                cfg->option_read[i] = true;
        }
    return v;
}

const char *uam_board_config_image(const uam_board_config *cfg, const char *name)
{
    const char *v = NULL;
    for (size_t i = 0; cfg && i < cfg->n_images; i++)
        if (strcmp(cfg->images[i].name, name) == 0)
            v = cfg->images[i].path;
    return v;
}

uam_netdev *uam_board_config_netdev(const uam_board_config *cfg, const char *name)
{
    uam_netdev *nd = NULL;
    for (size_t i = 0; cfg && i < cfg->n_netdevs; i++)
        if (strcmp(cfg->netdevs[i].name, name) == 0)
            nd = cfg->netdevs[i].nd;
    return nd;
}

struct uam_link_port *uam_board_config_link(const uam_board_config *cfg, const char *name)
{
    struct uam_link_port *p = NULL;
    for (size_t i = 0; cfg && i < cfg->n_links; i++)
        if (strcmp(cfg->links[i].name, name) == 0)
            p = cfg->links[i].port;
    return p;
}

/* ---- board registry ---------------------------------------------------- */

static const uam_board *registry[UAM_MAX_BOARDS];
static size_t n_registered;

uam_status uam_board_register_abi(const uam_board *board, const uam_abi_layout *abi)
{
    abi_require(abi, "uam_board_register");
    if (!board || !board->name || !board->build)
        return UAM_ERR_INVALID;
    for (size_t i = 0; i < n_registered; i++) {
        if (strcmp(registry[i]->name, board->name) == 0) {
            registry[i] = board;
            return UAM_OK;
        }
    }
    if (n_registered == UAM_MAX_BOARDS)
        return UAM_ERR_NOMEM;
    registry[n_registered++] = board;
    return UAM_OK;
}

const uam_board *uam_board_find(const char *name)
{
    for (size_t i = 0; i < n_registered; i++)
        if (strcmp(registry[i]->name, name) == 0)
            return registry[i];
    return NULL;
}

void uam_board_list(FILE *out)
{
    for (size_t i = 0; i < n_registered; i++)
        fprintf(out, "  %-12s %s\n", registry[i]->name,
                registry[i]->description ? registry[i]->description : "");
}
