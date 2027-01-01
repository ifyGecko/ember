/*
 * machine.c - Machine lifecycle, resets, and the board registry (uam/machine.h).
 *
 * The registry holds no boards of its own: linking the library does not pull
 * in any ISA or device. Programs register the boards they use.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/instrument.h"
#include "uam/machine_core.h"
#include "uam/slot.h"
#include "uam/stepped.h"

/* ---- the namespace ---------------------------------------------------------- */

static const uam_brick_type space_type = { .kind = UAM_KIND_SPACE, .type = "bus" };

/* The clock's rate, and where it stands. */
static void clock_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const uam_clock *c = UAM_CONTAINER_OF(b, uam_clock, brick);
    char t[96];
    snprintf(t, sizeof(t), "%llu ticks per second; now %llu", (unsigned long long)c->hz,
             (unsigned long long)uam_clock_now(c));
    line(ctx, t);
}

static const uam_brick_type clock_type = { .kind = UAM_KIND_CLOCK, .type = "instruction-clock",
                                           .describe = clock_describe };
/* The machine's clock of a machine whose hart counts on a cycle clock: the timeline,
 * which follows that hart's time (REDESIGN 19.4). */
static const uam_brick_type timeline_type = { .kind = UAM_KIND_CLOCK, .type = "timeline",
                                              .describe = clock_describe };

void uam_machine_clock_timeline(uam_machine *m)
{
    m->clock.brick.type = &timeline_type;
}

const char *uam_kind_name(uam_kind kind)
{
    static const char *const names[] = {
        [UAM_KIND_MACHINE] = "machine", [UAM_KIND_HART] = "hart", [UAM_KIND_SPACE] = "space",
        [UAM_KIND_CLOCK] = "clock", [UAM_KIND_WIRE] = "wire", [UAM_KIND_DEVICE] = "device",
        [UAM_KIND_PORT] = "port", [UAM_KIND_INSTRUMENT] = "instrument",
        [UAM_KIND_RUNNER] = "runner", [UAM_KIND_BACKEND] = "backend",
        [UAM_KIND_RECORDER] = "recorder",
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

const char *uam_machine_name(const uam_machine *m) { return m->name; }

bool uam_brick_name_valid(const char *name) { return name_valid(name); }

uam_brick *uam_machine_find(uam_machine *m, const char *name)
{
    for (uam_brick *b = m->bricks; name && b; b = b->next)
        if (!strcmp(b->name, name))
            return b;
    uam_instrument *i = uam_machine_find_instrument(m, name);
    return i ? &i->brick : NULL;
}

uam_brick *uam_machine_next(uam_machine *m, uam_brick *after)
{
    return after ? after->next : m->bricks;
}

/* The device table a snapshot restore keeps (snapshot.c) is the device list's, and its list
 * of outputs (wire.c) the bricks': a device removed (uam_machine_remove_device) drops both. */
static void drop_snap_devs(uam_machine *m)
{
    free(m->snap_devs);
    m->snap_devs = NULL;
    m->snap_devs_n = 0;
    free(m->snap_places);
    m->snap_places = NULL;
    m->snap_places_n = 0;
    uam_machine_mutes_drop(m);
}

void uam_machine_drop_restore_cache(uam_machine *m) { drop_snap_devs(m); }

void uam_machine_recheck_instruments(uam_machine *m) { m->instr_recheck = true; }

void uam_machine_keep_name(uam_machine *m, char *name)
{
    char **v = realloc(m->kept_names, sizeof(*v) * (m->n_kept_names + 1));
    if (!v)
        return;   /* out of memory: the name stays allocated, unowned */
    m->kept_names = v;
    m->kept_names[m->n_kept_names++] = name;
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
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing %s %s \"%s\" in %s: the world is %s",
                uam_kind_name(b->type->kind), type, b->name, uam_machine_name(m),
                uam_world_sealed(m->world) ? "sealed" : "refused at sealing");
        return UAM_ERR_SEALED;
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

uam_status uam_machine_place_brick(uam_machine *m, uam_brick *b) { return place(m, b); }

/* Take a brick off the list again (a placing that failed after it, a device removed). */
static void unplace(uam_machine *m, uam_brick *b)
{
    uam_brick **pp = &m->bricks;
    uam_brick *prev = NULL;
    while (*pp && *pp != b) {
        prev = *pp;
        pp = &(*pp)->next;
    }
    if (!*pp)
        return;
    *pp = b->next;
    if (m->bricks_last == b)
        m->bricks_last = prev;
    if (m->sealed_upto == b)
        m->sealed_upto = prev;
    /* The brick list sealing made (what a snapshot records) loses it too. */
    for (uint32_t i = 0; i < m->nlist; i++)
        if (m->list[i] == b) {
            memmove(&m->list[i], &m->list[i + 1], (m->nlist - i - 1) * sizeof(*m->list));
            m->nlist--;
            break;
        }
    b->machine = NULL;
    b->next = NULL;
    drop_snap_devs(m);
}

/* Scheduler kick: a timer was armed earlier than the current deadline; the
 * processor running now, if any, must leave its block. */
static void sched_kick(void *ctx)
{
    uam_cpu *cpu = ((uam_run *)ctx)->running;
    if (cpu)
        uam_cpu_request_exit(cpu);
}

/* The run state's reset handler: runs between instructions inside uam_run_harts
 * (reset_domain.c). */
static void machine_do_reset(void *ctx, uam_reset_kind kind)
{
    uam_machine_reset_requested(ctx, kind);
}

/* The reset brick's inputs: a high level requests a reset of the input's kind. Not one a
 * restore sets or asks for (state.h): the request, made or not, is the snapshot's. */
static void reset_sink(void *ctx, unsigned input, int level)
{
    uam_machine *m = ctx;
    if (level && !m->restoring)
        uam_run_request_reset(&m->run, input == UAM_RESET_CPU ? UAM_RESET_CPU : UAM_RESET_SYSTEM);
}

static const uam_brick_type resets_type = { .kind = UAM_KIND_MACHINE, .type = "machine-reset",
                                            .flags = UAM_BRICK_STATELESS };

/* The reset brick's notify offers: each call requests a reset of the offer's kind. */
static void request_system(void *ctx, uint64_t arg)
{
    (void)arg;
    reset_sink(ctx, UAM_RESET_SYSTEM, 1);
}

static void request_cpu(void *ctx, uint64_t arg)
{
    (void)arg;
    reset_sink(ctx, UAM_RESET_CPU, 1);
}

static const uam_port_notify_ops request_system_ops = { .notify = request_system };
static const uam_port_notify_ops request_cpu_ops = { .notify = request_cpu };

uam_brick *uam_machine_resets(uam_machine *m)
{
    if (!m)
        return NULL;
    if (!m->resets_placed) {
        m->resets = (uam_brick){ .type = &resets_type, .name = "reset" };
        if (place(m, &m->resets) != UAM_OK)
            return NULL;
        m->resets_placed = true;
        /* Any number of devices may request a reset: each input takes many wires, every
         * one a request of its own into the sink; each offer any number of ports. */
        uam_line_in(&m->resets, "system", reset_sink, m, UAM_RESET_SYSTEM);
        uam_line_in(&m->resets, "cpu", reset_sink, m, UAM_RESET_CPU);
        for (unsigned i = 0; i < uam_brick_nlines(&m->resets); i++)
            m->resets.lines->v[i]->many = true;
        uam_port_offer_notify(&m->resets, "system", &request_system_ops, m);
        uam_port_offer_notify(&m->resets, "cpu", &request_cpu_ops, m);
    }
    return &m->resets;
}

static const uam_brick_type stops_type = { .kind = UAM_KIND_MACHINE, .type = "machine-stop",
                                           .flags = UAM_BRICK_STATELESS };

/* The stop brick's notify offer: the run stops with the argument as its exit status. */
static void request_stop(void *ctx, uint64_t arg) { uam_machine_stop(ctx, (int64_t)arg); }

static const uam_port_notify_ops request_stop_ops = { .notify = request_stop };

uam_brick *uam_machine_stops(uam_machine *m)
{
    if (!m)
        return NULL;
    if (!m->stops_placed) {
        m->stops = (uam_brick){ .type = &stops_type, .name = "stop" };
        if (place(m, &m->stops) != UAM_OK)
            return NULL;
        m->stops_placed = true;
        uam_port_offer_notify(&m->stops, "status", &request_stop_ops, m);
    }
    return &m->stops;
}

/* ---- ABI handshake ------------------------------------------------------ */

bool uam_abi_check(const uam_abi_layout *caller, const char *entry)
{
    static const char *const names[] = { "uam_brick", "uam_device", "uam_cpu", "uam_timer",
                                         "uam_chardev", "uam_netdev", "uam_board",
                                         "uam_board_config" };
    const uam_abi_layout *lib = UAM_ABI_LAYOUT;
    if (caller->version != lib->version || caller->self != lib->self) {
        uam_log(UAM_LOG_ERROR, "abi", "%s: caller compiled against UAM ABI %u, library is ABI %u; "
                "rebuild one against the other's headers", entry, (unsigned)caller->version,
                (unsigned)lib->version);
        return false;
    }
    const uint32_t *got = &caller->brick, *want = &lib->brick;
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

void uam_abi_require(const uam_abi_layout *caller, const char *entry)
{
    /* Nothing has touched the caller's structs yet: a plain error exit is safe. */
    if (!uam_abi_check(caller, entry))
        exit(UAM_ABI_EXIT_STATUS);
}

/* The state a processor makes its accesses in (UAM_ACC_USER, UAM_ACC_SECURE), as its ISA
 * module reports it. */
static unsigned cpu_access_state(const uam_cpu *cpu)
{
    return cpu->isa->access_state ? cpu->isa->access_state(cpu) & (UAM_ACC_USER | UAM_ACC_SECURE)
                                  : 0;
}

/*
 * The master of an access a processor makes through space ctx (the bus's master op): the
 * hart running now, or, outside a run, the first hart that executes in the space; and
 * the state it is in. Asked only on the way to a device.
 */
static uam_brick *space_master(void *ctx, unsigned *state)
{
    const uam_space *s = ctx;
    const uam_machine *m = s->brick.machine;
    *state = 0;
    if (!m || !m->nharts)
        return NULL;
    const uam_cpu *cpu = m->run.running;
    for (uint32_t i = 0; (!cpu || cpu->bus != s->bus) && i < m->nharts; i++)
        cpu = m->harts[i]->cpu->bus == s->bus ? m->harts[i]->cpu : NULL;
    if (!cpu || cpu->bus != s->bus)
        return NULL;
    *state = cpu_access_state(cpu);
    return &cpu->hart->brick;
}

/* The master of an access through a hart's register space ctx: that hart, which is the
 * only one that reaches it (its ISA module, for one of its instructions). */
static uam_brick *reg_space_master(void *ctx, unsigned *state)
{
    const uam_space *s = ctx;
    *state = cpu_access_state(s->regs_of->cpu);
    return &s->regs_of->brick;
}

void uam_machine_setup(uam_machine *m, uam_world *w, char *name)
{
    m->world = w;
    m->name = name;
    uam_bus_init(&m->bus);
    uam_sched_init(&m->sched, NULL);
    m->space = (uam_space){ .brick = { .type = &space_type, .name = "bus" }, .bus = &m->bus };
    m->bus.master = space_master;
    m->bus.master_ctx = &m->space;
    m->bus.machine = m;
    m->clock = (uam_clock){ .brick = { .type = &clock_type, .name = "clock" }, .sched = &m->sched,
                            .hz = UAM_CLOCK_DEFAULT_HZ };
    uam_run_init(&m->run, &m->sched);
    m->run.machine_name = name;
    uam_sched_set_kick(&m->sched, sched_kick, &m->run);
    uam_run_set_reset_handler(&m->run, machine_do_reset, m);
}

/* Add space s, placed, to the machine's list of spaces. */
static uam_status add_space(uam_machine *m, uam_space *s)
{
    uam_space **n = realloc(m->spaces, sizeof(*n) * (m->nspaces + 1));
    if (!n)
        return UAM_ERR_NOMEM;
    m->spaces = n;
    n[m->nspaces++] = s;
    return UAM_OK;
}

uam_space *uam_machine_space(uam_machine *m)
{
    if (!m->space_placed) {
        if (place(m, &m->space.brick) != UAM_OK)
            return NULL;
        if (add_space(m, &m->space) != UAM_OK) {
            unplace(m, &m->space.brick);
            return NULL;
        }
        m->space_placed = true;
    }
    return &m->space;
}

static void space_free(uam_space *s)
{
    if (!s)
        return;
    if (s->bus)
        uam_bus_fini(s->bus);
    free(s->bus);
    free(s->name);
    free(s);
}

uam_space *uam_space_new(uam_machine *m, const char *name)
{
    /* The machine's first space is its default one, placed ahead of any other. */
    if (!uam_machine_space(m))
        return NULL;
    uam_space *s = calloc(1, sizeof(*s));
    char *nm = name ? strdup(name) : NULL;
    uam_bus *bus = calloc(1, sizeof(*bus));
    if (!s || !bus || (name && !nm)) {
        free(s);
        free(nm);
        free(bus);
        uam_log(UAM_LOG_ERROR, "machine", "placing space \"%s\" in %s: out of memory",
                name ? name : "", uam_machine_name(m));
        return NULL;
    }
    uam_bus_init(bus);
    bus->seq = m->bus.seq;   /* page generations unique across the machine's spaces */
    bus->master = space_master;
    bus->master_ctx = s;
    bus->machine = m;
    *s = (uam_space){ .brick = { .type = &space_type, .name = nm }, .bus = bus, .name = nm };
    if (place(m, &s->brick) != UAM_OK) {
        space_free(s);
        return NULL;
    }
    if (add_space(m, s) != UAM_OK) {
        unplace(m, &s->brick);
        space_free(s);
        uam_log(UAM_LOG_ERROR, "machine", "placing space \"%s\" in %s: out of memory", nm,
                uam_machine_name(m));
        return NULL;
    }
    return s;
}

uam_space *uam_hart_reg_space(uam_hart *h, const char *which)
{
    uam_machine *m = h ? h->brick.machine : NULL;
    if (!h || !which || !m) {
        uam_log(UAM_LOG_ERROR, "machine", "a register space of hart %s: %s",
                h && h->name ? h->name : "?", !h ? "no hart" : !which ? "no name"
                : "the hart is not placed in a machine");
        return NULL;
    }
    const uam_isa *isa = h->cpu->isa;
    unsigned i = 0;
    while (i < isa->n_reg_spaces && strcmp(isa->reg_spaces[i].name, which) != 0)
        i++;
    if (i == isa->n_reg_spaces) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: %s has no register space \"%s\"",
                uam_machine_name(m), h->name, isa->name, which);
        return NULL;
    }
    if (h->reg_spaces && h->reg_spaces[i])
        return h->reg_spaces[i];
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: placing its register space \"%s\": the world "
                "is %s", uam_machine_name(m), h->name, which,
                uam_world_sealed(m->world) ? "sealed" : "refused at sealing");
        return NULL;
    }
    if (!h->reg_spaces && !(h->reg_spaces = calloc(isa->n_reg_spaces, sizeof(*h->reg_spaces)))) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: placing its register space \"%s\": out of "
                "memory", uam_machine_name(m), h->name, which);
        return NULL;
    }
    char name[128];
    snprintf(name, sizeof(name), "%s.%s", h->name ? h->name : "", which);
    uam_space *s = uam_space_new(m, name);
    if (!s)
        return NULL;
    s->regs_of = h;
    s->bus->master = reg_space_master;
    h->reg_spaces[i] = s;
    return s;
}

unsigned uam_machine_nspaces(const uam_machine *m) { return m->nspaces; }

uam_space *uam_machine_space_at(uam_machine *m, unsigned i)
{
    return i < m->nspaces ? m->spaces[i] : NULL;
}

uam_clock *uam_machine_clock(uam_machine *m)
{
    if (!m->clock_placed) {
        if (place(m, &m->clock.brick) != UAM_OK)
            return NULL;
        m->clock_placed = true;
    }
    return &m->clock;
}

/* A hart's processor and executor, allocated together (the run loop and the JIT reach
 * both on every block), in an allocation that begins a page, the processor
 * HART_CORE_OFFSET bytes into it. Not at the page's start: the processor's first bytes,
 * which translated code reads and writes on every block, would then share their low
 * twelve address bits with the first bytes of everything else that begins a page (guest
 * memory, the bus's tables), and the host holds a load from one behind a store to the
 * other (4K aliasing): some guests ran several per cent slower so. */
typedef struct hart_core {
    uam_cpu  cpu;
    uam_exec exec;
} hart_core;

#define HART_CORE_OFFSET 0xEC0u
#define HART_CORE_ALLOC  ((HART_CORE_OFFSET + sizeof(hart_core) + 4095u) & ~(size_t)4095u)

static hart_core *hart_core_new(void)
{
    char *p = aligned_alloc(4096, HART_CORE_ALLOC);
    if (!p)
        return NULL;
    memset(p, 0, HART_CORE_ALLOC);
    return (hart_core *)(void *)(p + HART_CORE_OFFSET);
}

static void hart_core_free(hart_core *c)
{
    if (c)
        free((char *)c - HART_CORE_OFFSET);
}

static void hart_free(uam_hart *h)
{
    if (!h)
        return;
    if (h->cpu) {
        if (h->cpu->isa_state)
            h->cpu->isa->fini(h->cpu);
        free(h->cpu->regfile);
        free(h->cpu->dtlb_scope);
    }
    hart_core_free((hart_core *)(void *)h->cpu);   /* cpu is the core's first member */
    uam_brick_lines_free(&h->brick);
    uam_brick_ports_free(&h->brick);
    free(h->reg_spaces);   /* the spaces are the machine's */
    free(h->helper_calls);
    uam_stepped_free(h);
    uam_hart_views_free(h);
    free(h->name);
    free(h);
}

uam_hart *uam_machine_add_hart(uam_machine *m, const char *name, const uam_isa *isa)
{
    const char *mname = uam_machine_name(m);
    if (!isa) {
        uam_log(UAM_LOG_ERROR, "machine", "placing hart \"%s\" in %s: no ISA", name ? name : "",
                mname);
        return NULL;
    }
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing hart %s \"%s\" in %s: the world is sealed",
                isa->name, name ? name : "", mname);
        return NULL;
    }
    bool instrumented = uam_machine_harts_instrumented(m);
    for (uint32_t k = 0; k < m->nharts; k++)
        instrumented |= uam_exec_instrumented(m->harts[k]->exec);
    if (instrumented) {
        uam_log(UAM_LOG_ERROR, "machine", "placing hart %s \"%s\" in %s: its harts have "
                "instruments (hooks, observers, passes, coverage, history, an instrument on a "
                "hart or the machine); place every hart before them", isa->name,
                name ? name : "", mname);
        return NULL;
    }
    const uint32_t i = m->nharts;
    uam_hart **harts = realloc(m->harts, sizeof(*harts) * (i + 1));
    if (!harts)
        return NULL;
    m->harts = harts;
    uam_hart *h = calloc(1, sizeof(*h));
    hart_core *core = hart_core_new();
    uam_cpu *cpu = core ? &core->cpu : NULL;
    uam_exec *x = core ? &core->exec : NULL;
    char *nm = name ? strdup(name) : NULL;
    if (h) {
        h->cpu = cpu;
        h->exec = x;
        h->name = nm;
    }
    if (!h || !core || (name && !nm) || !(cpu->regfile = calloc(1, isa->regfile_size + isa->regfile_scratch))) {
        if (h)
            hart_free(h);
        else {
            hart_core_free(core);
            free(nm);
        }
        uam_log(UAM_LOG_ERROR, "machine", "placing hart %s in %s: out of memory", isa->name, mname);
        return NULL;
    }
    h->type = (uam_brick_type){ .kind = UAM_KIND_HART, .type = isa->name };
    h->brick.type = &h->type;
    h->brick.name = h->name;
    if (place(m, &h->brick) != UAM_OK) {
        hart_free(h);
        return NULL;
    }
    /* What a hart works on: the machine's address space and clock, placed after the
     * first hart when the board placed neither. */
    if (!uam_machine_space(m) || !uam_machine_clock(m)) {
        unplace(m, &h->brick);
        hart_free(h);
        return NULL;
    }
    cpu->isa = isa;
    cpu->bus = &m->bus;
    cpu->clock = &m->clock;
    cpu->regfile_size = isa->regfile_size;
    cpu->index = i;
    h->arch_id = i;
    uam_cpu_set_order(cpu, isa->byte_order == UAM_ORDER_BIG);  /* little unless fixed big */
    cpu->next_hart = cpu;
    cpu->hart = h;     /* the module's init publishes the hart's line ends on it */
    uam_status st = isa->init(cpu);
    if (st == UAM_OK && (st = uam_exec_init(x, cpu, &m->sched)) != UAM_OK)
        x->cpu = NULL;
    if (st == UAM_OK && (st = uam_run_add(&m->run, x)) != UAM_OK)
        uam_exec_fini(x);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "machine", "placing hart %s \"%s\" in %s: %s", isa->name, h->name,
                mname, uam_status_str(st));
        unplace(m, &h->brick);
        hart_free(h);
        return NULL;
    }
    cpu->hart = h;
    m->harts[i] = h;
    m->nharts = i + 1;
    if (!i)
        return h;
    cpu->next_hart = m->harts[0]->cpu;                 /* the last processor of the ring */
    m->harts[i - 1]->cpu->next_hart = cpu;
    return h;
}

uam_status uam_machine_add_harts(uam_machine *m, const uam_isa *isa, unsigned count)
{
    for (unsigned k = 0; k < count; k++) {
        char name[24];
        snprintf(name, sizeof(name), "hart%u", (unsigned)m->nharts);
        if (!uam_machine_add_hart(m, name, isa)) {
            const uam_brick *o = uam_machine_find(m, name);
            return uam_world_closed(m->world) ? UAM_ERR_SEALED
                 : o && o->type->kind != UAM_KIND_HART ? UAM_ERR_EXISTS : UAM_ERR_INVALID;
        }
    }
    return UAM_OK;
}

/* A device placed by uam_device_new, taken down: its destroy op frees what the device
 * allocated itself, then the allocation uam_device_new made goes. */
/* A device's ends and allocation, after its destroy op ran. */
static void device_release(uam_brick *b)
{
    uam_brick_lines_free(b);
    uam_brick_ports_free(b);
    free(uam_device_of(b));
}

static void device_free(uam_brick *b)
{
    if (b->type->destroy)
        b->type->destroy(b);
    device_release(b);
}

void uam_machine_guards_fini(uam_machine *m);   /* guard.c */

void uam_machine_destroy(uam_machine *m)
{
    /* Nothing fires any more. Disarm every timer while its owner is still there,
     * so that an owner outside the machine (a link node, a host backend) can
     * let go of its own afterwards without walking a list of freed ones. */
    uam_sched_cancel_all(&m->sched);
    if (m->board_fini)
        m->board_fini(m);
    m->board_fini = NULL;
    if (m->monitor_offers_fini)
        m->monitor_offers_fini(m);
    uam_machine_instruments_fini(m);
    uam_machine_guards_fini(m);   /* the hits' record, after the guard sets */
    uam_machine_lines_fini(m);
    /* The devices go in the reverse of the order placed (a device before the ones placed
     * ahead of it, which it may have been given): first each one's destroy op, if it has
     * one, while the rest of the machine is whole (every brick's line and port ends, the
     * harts, the run state: a destroy op may lower its line into a hart or a reset domain,
     * or ask its ports for their peers); then, below, the machine frees the allocation
     * uam_device_new made. The harts, the space and the clock are the machine's own and
     * go below. */
    uam_brick *rev = NULL, *wires = NULL, *domains = NULL, *others = NULL;
    for (uam_brick *b = m->bricks, *n; b; b = n) {
        n = b->next;
        if (b->type->kind == UAM_KIND_DEVICE) {
            b->next = rev;
            rev = b;
        } else if (b->type->kind == UAM_KIND_WIRE) {
            b->next = wires;
            wires = b;
        } else if (uam_brick_is_reset_domain(b)) {
            b->next = domains;
            domains = b;
        } else {
            b->next = others;
            others = b;
        }
    }
    for (uam_brick *b = rev; b; b = b->next)
        if (b->type->destroy)
            b->type->destroy(b);
    for (uint32_t i = 0; i < m->nharts; i++)
        uam_exec_fini(m->harts[i]->exec);
    uam_run_fini(&m->run);
    uam_subs_free(&m->reset_hooks);
    free(m->snap_devs);
    free(m->snap_places);
    free(m->mutes);
    free(m->seal_bases);
    /* The ends of the bricks that are not devices or wires (harts, the reset and stop
     * bricks, reset domains), then the devices with theirs. */
    for (uam_brick *b = others; b; b = b->next) {
        uam_brick_lines_free(b);
        uam_brick_ports_free(b);
    }
    for (uam_brick *b = domains; b; b = b->next) {
        uam_brick_lines_free(b);
        uam_brick_ports_free(b);
    }
    for (uam_brick *b = rev, *n; b; b = n) {
        n = b->next;
        device_release(b);
    }
    /* The wire bricks hold the branches devices' sinks were connected through. */
    for (uam_brick *b = wires, *n; b; b = n) {
        n = b->next;
        uam_wire_brick_free(b);
    }
    /* The reset domains, whose inputs the devices' lines ran into. */
    for (uam_brick *b = domains, *n; b; b = n) {
        n = b->next;
        uam_reset_domain_free(b);
    }
    uam_machine_cross_fini(m);    /* the ends of the cross wires into it, the wired-ORs gone */
    uam_machine_crossings_fini(m);   /* its crossing queues (crossing.c) */
    uam_machine_slots_free(m);
    uam_machine_drives_free(m);
    uam_subs_free(&m->i2c_obs);
    uam_subs_free(&m->spi_obs);
    m->n_wires = 0;
    m->bricks = m->bricks_last = m->sealed_upto = NULL;
    for (uint32_t i = 0; i < m->n_joins; i++) {
        free(m->joins[i].data);
        free(m->joins[i].name);
    }
    free(m->joins);
    for (uint32_t i = 0; i < m->n_images; i++)
        free(m->images[i].path);
    free(m->images);
    m->images = NULL;
    m->n_images = 0;
    m->joins = NULL;
    m->n_joins = m->cap_joins = 0;
    free(m->list);
    m->list = NULL;
    m->nlist = 0;
    for (uint32_t i = 0; i < m->nharts; i++)
        hart_free(m->harts[i]);
    free(m->harts);
    m->harts = NULL;
    m->nharts = 0;
    /* The clock nodes, whose bricks were on the list: after the harts, whose ISA's fini may
     * cancel a timer on its hart's clock (a cycle clock is one of them). */
    uam_machine_clocks_free(m);
    for (uint32_t i = 0; i < m->n_state_parts; i++)
        free(m->state_parts[i].name);
    free(m->state_parts);
    m->state_parts = NULL;
    m->n_state_parts = m->cap_state_parts = 0;
    free(m->stall_decl);
    m->stall_decl = NULL;
    m->n_stall_decl = 0;
    for (uint32_t i = 0; i < m->n_inputs; i++)
        free(m->inputs[i].name);
    free(m->inputs);
    m->inputs = NULL;
    m->n_inputs = m->cap_inputs = 0;
    for (uint32_t i = 0; i < m->n_unrestorable; i++) {
        free(m->unrestorable[i].what);
        free(m->unrestorable[i].remedy);
    }
    free(m->unrestorable);
    m->unrestorable = NULL;
    m->n_unrestorable = 0;
    for (uint32_t i = 1; i < m->nspaces; i++)
        space_free(m->spaces[i]);
    free(m->spaces);
    m->spaces = NULL;
    m->nspaces = 0;
    free(m->access_bits);
    m->access_bits = NULL;
    m->n_access_bits = 0;
    uam_bus_fini(&m->bus);
    for (uint32_t i = 0; i < m->n_kept_names; i++)
        free(m->kept_names[i]);
    free(m->kept_names);
    m->kept_names = NULL;
    m->n_kept_names = 0;
}

/* A device's UAM_ACC_BOARD bits (uam_device_set_access_bits). */
struct uam_access_bits {
    const uam_device *dev;
    unsigned          bits;
};

uam_status uam_device_set_access_bits(uam_device *dev, unsigned bits)
{
    uam_machine *m = dev ? dev->brick.machine : NULL;
    if (!m || (bits & ~UAM_ACC_BOARD)) {
        uam_log(UAM_LOG_ERROR, "machine", "setting the access bits of %s: %s",
                dev && dev->brick.name ? dev->brick.name : "no device",
                !m ? "the device is not placed in a machine"
                   : "the bits a board gives its masters are UAM_ACC_BOARD's");
        return UAM_ERR_INVALID;
    }
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s/%s: setting its access bits: the world is %s",
                uam_machine_name(m), dev->brick.name, uam_world_sealed(m->world) ? "sealed"
                : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    for (uint32_t i = 0; i < m->n_access_bits; i++)
        if (m->access_bits[i].dev == dev) {
            m->access_bits[i].bits = bits;
            return UAM_OK;
        }
    struct uam_access_bits *n = realloc(m->access_bits, sizeof(*n) * (m->n_access_bits + 1));
    if (!n)
        return UAM_ERR_NOMEM;
    m->access_bits = n;
    n[m->n_access_bits++] = (struct uam_access_bits){ .dev = dev, .bits = bits };
    return UAM_OK;
}

unsigned uam_device_access_bits(const uam_device *dev)
{
    const uam_machine *m = dev ? dev->brick.machine : NULL;
    for (uint32_t i = 0; m && i < m->n_access_bits; i++)
        if (m->access_bits[i].dev == dev)
            return m->access_bits[i].bits;
    return 0;
}

/* The access a bus of dev's machine has dev serving: the first space's bus, then the
 * others in the order placed (register spaces among them). A device placed in no machine
 * (a register view): those of the machine whose spaces map it. */
const uam_access *uam_device_access(const uam_device *dev)
{
    uam_machine *m = !dev ? NULL : dev->brick.machine ? dev->brick.machine : dev->home;
    if (!m)
        return NULL;
    if (m->bus.serving == dev)
        return uam_bus_serving(&m->bus, dev);
    for (uint32_t i = 0; i < m->nspaces; i++)
        if (m->spaces[i]->bus->serving == dev)
            return uam_bus_serving(m->spaces[i]->bus, dev);
    return NULL;
}

static uam_status note(uam_machine *m, const char *what, const char *remedy, bool write_through)
{
    if (!what || !remedy)
        return UAM_ERR_INVALID;
    struct uam_unrestorable *n = realloc(m->unrestorable, sizeof(*n) * (m->n_unrestorable + 1));
    if (!n)
        return UAM_ERR_NOMEM;
    m->unrestorable = n;
    char *w = strdup(what), *r = strdup(remedy);
    if (!w || !r) {
        free(w);
        free(r);
        return UAM_ERR_NOMEM;
    }
    n[m->n_unrestorable++] = (struct uam_unrestorable){ w, r, write_through };
    return UAM_OK;
}

uam_status uam_machine_note_unrestorable(uam_machine *m, const char *what, const char *remedy)
{
    return note(m, what, remedy, false);
}

uam_status uam_machine_note_write_through(uam_machine *m, const char *what, const char *remedy)
{
    return note(m, what, remedy, true);
}

bool uam_machine_writes_through(const uam_machine *m, uint32_t i)
{
    return i < m->n_unrestorable && m->unrestorable[i].write_through;
}

uint32_t uam_machine_n_unrestorable(const uam_machine *m) { return m->n_unrestorable; }

const char *uam_machine_unrestorable(const uam_machine *m, uint32_t i, const char **remedy)
{
    if (i >= m->n_unrestorable)
        return NULL;
    if (remedy)
        *remedy = m->unrestorable[i].remedy;
    return m->unrestorable[i].what;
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

void *uam_device_new_abi(uam_machine *m, const char *name, size_t size,
                         const uam_device_ops *ops, const uam_abi_layout *abi)
{
    uam_abi_require(abi, "uam_device_new");
    const char *type = ops && ops->brick.type ? ops->brick.type : "?";
    if (!ops || ops->brick.kind != UAM_KIND_DEVICE || size < sizeof(uam_device)) {
        uam_log(UAM_LOG_ERROR, "machine", "creating \"%s\" (%s) in %s: not a device's type",
                name ? name : "", type, uam_machine_name(m));
        return NULL;
    }
    const size_t len = name ? strlen(name) + 1 : 1;
    uam_device *dev = calloc(1, size + len);
    if (!dev) {
        uam_log(UAM_LOG_ERROR, "machine", "creating %s \"%s\" in %s: out of memory", type,
                name ? name : "", uam_machine_name(m));
        return NULL;
    }
    char *nm = (char *)dev + size;
    if (name)
        memcpy(nm, name, len);
    uam_device_init(dev, ops, nm);
    if (place(m, &dev->brick) != UAM_OK) {
        free(dev);
        return NULL;
    }
    return dev;
}

uam_status uam_machine_remove_device(uam_machine *m, uam_device *dev)
{
    if (!dev || dev->brick.machine != m || dev->brick.type->kind != UAM_KIND_DEVICE)
        return UAM_ERR_INVALID;
    if (uam_brick_cross_wired(&dev->brick)) {
        char path[200];
        uam_log(UAM_LOG_ERROR, "machine", "removing %s: a cross wire runs from or into it",
                uam_brick_path(&dev->brick, path, sizeof(path)));
        return UAM_ERR_INVALID;
    }
    if (uam_world_closed(m->world) && uam_brick_remote_owner(&dev->brick)) {
        char path[200];
        uam_log(UAM_LOG_ERROR, "machine", "removing %s: it is a remote window, an edge of the "
                "world's time", uam_brick_path(&dev->brick, path, sizeof(path)));
        return UAM_ERR_INVALID;
    }
    if (m->slots && (uam_device_slot(dev) || uam_slot_of_occupant(dev))) {
        char path[200];
        uam_log(UAM_LOG_ERROR, "machine", "removing %s: it is %s",
                uam_brick_path(&dev->brick, path, sizeof(path)),
                uam_device_slot(dev) ? "a slot" : "a slot's occupant");
        return UAM_ERR_INVALID;
    }
    if (uam_device_has_media_(dev)) {
        char path[200];
        uam_log(UAM_LOG_ERROR, "machine", "removing %s: it has a drive (media.h)",
                uam_brick_path(&dev->brick, path, sizeof(path)));
        return UAM_ERR_INVALID;
    }
    /* Every join that names it goes with it, carried out or not: first its wires and ports,
     * whose other ends let go of it, then the rest, and those another machine of the world
     * recorded (which sealing refuses). A device placed later may have its address. */
    uam_machine_wires_drop(m, &dev->brick);
    uam_machine_ports_drop(m, &dev->brick);
    for (unsigned w = 0; w < m->world->n; w++) {
        uam_machine *x = m->world->machines[w];
        uint32_t k = 0;
        for (uint32_t i = 0; i < x->n_joins; i++) {
            uam_join *j = &x->joins[i];
            if (j->from != &dev->brick && !(j->in && j->in->brick == &dev->brick)) {
                x->joins[k++] = *j;
                continue;
            }
            if (j->kind == UAM_JOIN_CLOCK)
                x->n_clock_joins--;
            free(j->data);
            free(j->name);
        }
        x->n_joins = k;
    }
    /* Its declared stall and its access bits. */
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->n_stall_decl; i++)
        if (m->stall_decl[i].dev != dev)
            m->stall_decl[n++] = m->stall_decl[i];
    m->n_stall_decl = n;
    n = 0;
    for (uint32_t i = 0; i < m->n_access_bits; i++)
        if (m->access_bits[i].dev != dev)
            m->access_bits[n++] = m->access_bits[i];
    m->n_access_bits = n;
    unplace(m, &dev->brick);
    device_free(&dev->brick);
    return UAM_OK;
}

void uam_machine_note_changed(uam_machine *m) { uam_machine_touch_(m); }

/* A machine in the middle of an access through a remote window, its owner run up to the
 * access's time (a device of the owner's resetting it from inside that run): its hart is
 * inside an instruction, its executor inside a block. Refused, the same way every time. */
bool uam_machine_reset_refused(const uam_machine *m)
{
    if (!m->remote_busy)
        return false;
    uam_log(UAM_LOG_ERROR, "machine", "resetting %s: it is in the middle of an access through a "
            "remote window, whose owner runs (from inside that run, a reset of it goes through a "
            "cross wire into its reset line, which reaches it at its own time)",
            uam_machine_name(m));
    return true;
}

uam_status uam_machine_reset(uam_machine *m, uint64_t entry)
{
    if (!uam_world_sealed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "resetting %s: its world is not sealed (uam_world_seal "
                "performs the first reset)", uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    if (uam_machine_reset_refused(m))
        return UAM_ERR_INVALID;
    m->reset_pc = entry;
    m->snap_touched = true;
    uam_run *c = &m->run;
    if (!c->running) {
        /* A reset from the host starts the interleaving afresh (one requested
         * by the guest happens inside a slice, which carries on). */
        c->slice_cpu = 0;
        c->slice_left = 0;
        c->round_ran = false;
    }
    if (m->n_driven)   /* what tools held goes back to the wires, as the bricks reset */
        uam_machine_lines_release(m, true);
    for (uam_brick *b = m->bricks; b; b = b->next)
        if (b->type->reset && !uam_brick_parked(b))
            b->type->reset(b, UAM_RESET_SYSTEM);
    uam_machine_instruments_reset(m);
    for (uint32_t i = 0; i < m->nharts; i++)
        uam_hart_cpu_reset(m->harts[i]);
    m->was_reset = true;
    if (m->n_images) {
        /* The images go in through the harts' reset state; the harts are reset once more
         * so that what a reset reads from memory (a vector) finds them. */
        uam_machine_load_images(m);
        for (uint32_t i = 0; i < m->nharts; i++)
            uam_hart_cpu_reset(m->harts[i]);
    }
    return UAM_OK;
}

unsigned uam_machine_ncpus(const uam_machine *m) { return m->nharts; }

/* ---- what a board sets --------------------------------------------------------- */

void uam_machine_set_board_name(uam_machine *m, const char *name) { m->board_name = name; }
const char *uam_machine_board_name(const uam_machine *m)          { return m->board_name; }
void uam_machine_set_reset_pc(uam_machine *m, uint64_t pc)        { m->reset_pc = pc; }
uint64_t uam_machine_reset_pc(const uam_machine *m)               { return m->reset_pc; }

int uam_machine_add_reset_hook(uam_machine *m, uam_machine_reset_hook fn, void *ctx)
{
    return fn ? uam_subs_add(&m->reset_hooks, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_reset_hook(uam_machine *m, int id)
{
    uam_subs_remove(&m->reset_hooks, id);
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


/* ---- running: the machine's run state ------------------------------------------------ */

void uam_machine_stop(uam_machine *m, int64_t status)        { uam_run_stop(&m->run, status); }
int64_t uam_machine_stop_status(const uam_machine *m)         { return m->run.stop_status; }
uam_hart *uam_machine_ended_by(const uam_machine *m)
{
    return m->run.ended_by ? m->harts[m->run.ended_by->index] : NULL;
}
/* The request's orders: exec.h (uam_run.stop_request). Pending: acquire, so that a caller
 * that sees it sees the status set before it; the others relaxed (no data rides on them). */
bool uam_machine_stop_pending(const uam_machine *m)
{
    return atomic_load_explicit(&m->run.stop_request, memory_order_acquire);
}
void uam_machine_cancel_stop(uam_machine *m)
{
    atomic_store_explicit(&m->run.stop_request, false, memory_order_relaxed);
}
void uam_machine_set_stop_status(uam_machine *m, int64_t status) { m->run.stop_status = status; }
void uam_machine_request_stop(uam_machine *m)
{
    atomic_store_explicit(&m->run.stop_request, true, memory_order_relaxed);
}
void uam_machine_set_max_time(uam_machine *m, uint64_t tick)  { m->run.max_time = tick; }
uint64_t uam_machine_max_time(const uam_machine *m)           { return m->run.max_time; }
void uam_machine_set_max_stall(uam_machine *m, uint64_t rounds) { m->run.max_stall = rounds; }
uam_run *uam_machine_run_state(uam_machine *m)                { return &m->run; }

void uam_machine_stop_at_fault(uam_machine *m, uam_stop_reason why)
{
    uam_exec_request_stop_at_fault(uam_machine_exec(m, uam_machine_current_cpu(m)), NULL, why);
}

uam_cpu *uam_machine_cpu(uam_machine *m, unsigned i)
{
    return i < m->nharts ? m->harts[i]->cpu : NULL;
}

uam_exec *uam_machine_exec(uam_machine *m, unsigned i)
{
    return i < m->nharts ? m->harts[i]->exec : NULL;
}

unsigned uam_machine_current_cpu(void *ctx)
{
    uam_machine *m = ctx;
    return m->run.running ? m->run.running->index : 0;
}

void uam_machine_set_quantum(uam_machine *m, uint32_t insns)
{
    m->run.quantum = insns;
}

/* ---- frames --------------------------------------------------------------- */

uam_status uam_machine_set_frames(uam_machine *m, uint64_t first, uint64_t period)
{
    if (!m || !period || period >= UAM_SCHED_TIME_MAX || first >= UAM_SCHED_TIME_MAX) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: frames of %llu ticks from tick %llu: a period is at "
                "least 1, and both are below the horizon", m ? uam_machine_name(m) : "no machine",
                (unsigned long long)period, (unsigned long long)first);
        return UAM_ERR_INVALID;
    }
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: declaring its frames: the world is %s",
                uam_machine_name(m), uam_world_sealed(m->world) ? "sealed" : "refused at sealing");
        return UAM_ERR_SEALED;
    }
    m->frame_first = first;
    m->frame_period = period;
    return UAM_OK;
}

bool uam_machine_frame_at(const uam_machine *m, uint64_t k, uint64_t *tick)
{
    if (!m || !m->frame_period || k > (UAM_SCHED_TIME_MAX - 1 - m->frame_first) / m->frame_period)
        return false;
    if (tick)
        *tick = m->frame_first + k * m->frame_period;
    return true;
}

/* ---- observers on every processor --------------------------------------- */

uam_status uam_machine_add_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    for (uint32_t i = 0; i < m->nharts; i++) {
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
    for (uint32_t i = 0; i < m->nharts; i++)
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
    for (uint32_t i = 0; i < m->nharts; i++)
        if (machine_subs(m, i, k)->next_id > id)
            id = machine_subs(m, i, k)->next_id;
    for (uint32_t i = 0; i < m->nharts; i++) {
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
    for (uint32_t i = 0; i < m->nharts; i++)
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

bool uam_machine_set_jit(uam_machine *m, bool on)
{
    bool all = true;
    for (uint32_t i = 0; i < m->nharts; i++)
        all &= uam_hart_set_jit(m->harts[i], on) == on;
    return all && on;
}

void uam_machine_set_chain(uam_machine *m, bool on)
{
    for (uint32_t i = 0; i < m->nharts; i++)
        uam_hart_set_chain(m->harts[i], on);
}

void uam_machine_set_optimize(uam_machine *m, bool on)
{
    for (uint32_t i = 0; i < m->nharts; i++)
        uam_hart_set_optimize(m->harts[i], on);
}

void uam_machine_set_verify(uam_machine *m, bool on)
{
    for (uint32_t i = 0; i < m->nharts; i++)
        uam_hart_set_verify(m->harts[i], on);
}

void uam_machine_set_max_block(uam_machine *m, uint32_t n)
{
    for (uint32_t i = 0; i < m->nharts; i++)
        uam_hart_set_max_block(m->harts[i], n);
}

uam_status uam_machine_add_pass(uam_machine *m, const uam_pass *p)
{
    for (uint32_t i = 0; i < m->nharts; i++) {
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
    for (uint32_t i = 0; i < m->nharts; i++)
        any |= uam_exec_remove_pass(uam_machine_exec(m, i), p);
    return any;
}

uam_status uam_machine_count_helpers(uam_machine *m, bool on)
{
    for (uint32_t i = 0; i < m->nharts; i++) {
        uam_hart *h = m->harts[i];
        if (!on) {
            uam_exec_set_helper_calls(h->exec, NULL);
            free(h->helper_calls);
            h->helper_calls = NULL;
        } else if (!h->helper_calls && h->cpu->isa->helpers.count) {
            h->helper_calls = calloc(h->cpu->isa->helpers.count, sizeof *h->helper_calls);
            if (!h->helper_calls)
                return UAM_ERR_NOMEM;
            uam_exec_set_helper_calls(h->exec, h->helper_calls);
        }
    }
    return UAM_OK;
}

void uam_machine_helper_calls(const uam_machine *m,
                              void (*fn)(void *ctx, const char *name, uint64_t calls), void *ctx)
{
    for (uint32_t i = 0; i < m->nharts; i++) {
        const uam_hart *h = m->harts[i];
        const uam_helper_table *t = &h->cpu->isa->helpers;
        if (!h->helper_calls)
            continue;
        bool seen_isa = false;   /* an earlier hart of the same table has reported it */
        for (uint32_t j = 0; j < i && !seen_isa; j++)
            seen_isa = m->harts[j]->helper_calls && m->harts[j]->cpu->isa->helpers.desc == t->desc;
        if (seen_isa)
            continue;
        for (uint32_t k = 0; k < t->count; k++) {
            uint64_t n = 0;
            for (uint32_t j = i; j < m->nharts; j++)
                if (m->harts[j]->helper_calls && m->harts[j]->cpu->isa->helpers.desc == t->desc)
                    n += m->harts[j]->helper_calls[k];
            if (n)
                fn(ctx, t->desc[k].name ? t->desc[k].name : "?", n);
        }
    }
}

void uam_machine_get_stats(const uam_machine *m, uam_exec_stats *out)
{
    *out = (uam_exec_stats){ 0 };
    for (uint32_t i = 0; i < m->nharts; i++) {
        const uam_exec_stats *s = &m->harts[i]->exec->stats;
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
        out->jit_epochs_xlate += s->jit_epochs_xlate;
        out->jit_epochs_tc += s->jit_epochs_tc;
        out->jit_epochs_key += s->jit_epochs_key;
        out->jit_unlinks += s->jit_unlinks;
        out->jit_links += s->jit_links;
        out->jit_slot_links += s->jit_slot_links;
        out->jit_dtlb_handoffs += s->jit_dtlb_handoffs;
        out->jit_arena_flushes += s->jit_arena_flushes;
    }
    /* The counters kept elsewhere than in the translators' stats. */
    out->idle_ticks += m->run.idle_ticks;
    out->resets += m->run.resets;
    out->blocks_dropped = out->dtlb_flushes = out->xlate_changes = 0;
    for (uint32_t i = 0; i < m->nharts; i++) {
        const uam_exec *x = m->harts[i]->exec;
        out->blocks_dropped += x->tc.dropped;
        out->dtlb_flushes += x->cpu->dtlb_flushes;
        out->xlate_changes += x->cpu->xlate_gen;
        out->xlate_switches += x->cpu->xlate_switches;
        out->xlate_full += x->cpu->xlate_full;
        out->xlate_page_calls += x->cpu->xlate_page_calls;
        out->xlate_page_code += x->cpu->xlate_page_code;
        out->xlate_page_unbounded += x->cpu->xlate_page_unbounded;
        out->isa_walks += x->cpu->isa_walks;
        out->dtlb_page_drops += x->cpu->dtlb_page_drops;
        out->dtlb_kept += x->cpu->dtlb_kept;
        out->remaps_held += x->tc.remaps_held;
        out->remaps_failed += x->tc.remaps_failed;
        out->blocks_dropped_key += x->tc.dropped_key;
        out->blocks_dropped_code += x->tc.dropped_code;
        out->blocks_replaced += x->tc.replaced;
        out->tcache_flushes += x->tc.flushes;
        out->tcache_full_flushes += x->tc.flushes_full;
        if (x->tc.max_blocks > out->tcache_max_blocks)
            out->tcache_max_blocks = x->tc.max_blocks;
    }
}

uint64_t uam_machine_icount(const uam_machine *m)
{
    uint64_t n = 0;
    for (uint32_t i = 0; i < m->nharts; i++)
        n += m->harts[i]->cpu->icount;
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

/* Process-wide, written before any world is sealed and read by any thread after: the
 * entries and the count are atomic, so a reader on another thread sees whole entries
 * without a lock. Registration itself is the program's start-up, on one thread. */
static _Atomic(const uam_board *) registry[UAM_MAX_BOARDS];
static atomic_size_t n_registered;

uam_status uam_board_register_abi(const uam_board *board, const uam_abi_layout *abi)
{
    uam_abi_require(abi, "uam_board_register");
    if (!board || !board->name || !board->build)
        return UAM_ERR_INVALID;
    const unsigned alive = uam_sealed_worlds();
    if (alive) {
        uam_log(UAM_LOG_ERROR, "board", "registering board \"%s\": %u sealed world%s alive; "
                "boards are registered before any world is sealed", board->name, alive,
                alive == 1 ? " is" : "s are");
        return UAM_ERR_SEALED;
    }
    const size_t n = atomic_load(&n_registered);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(atomic_load(&registry[i])->name, board->name) == 0) {
            atomic_store(&registry[i], board);
            return UAM_OK;
        }
    }
    if (n == UAM_MAX_BOARDS)
        return UAM_ERR_NOMEM;
    atomic_store(&registry[n], board);
    atomic_store(&n_registered, n + 1);   /* the entry is whole before it is counted */
    return UAM_OK;
}

const uam_board *uam_board_find(const char *name)
{
    const size_t n = atomic_load(&n_registered);
    for (size_t i = 0; i < n; i++) {
        const uam_board *b = atomic_load(&registry[i]);
        if (strcmp(b->name, name) == 0)
            return b;
    }
    return NULL;
}

void uam_board_list(FILE *out)
{
    const size_t n = atomic_load(&n_registered);
    for (size_t i = 0; i < n; i++) {
        const uam_board *b = atomic_load(&registry[i]);
        fprintf(out, "  %-12s %s\n", b->name, b->description ? b->description : "");
    }
}
