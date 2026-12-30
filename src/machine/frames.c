/*
 * frames.c - Call tracking as an instrument on a hart or on every hart (uam/frames.h) and
 * the return guard on top (uam/guard.h): a frame state per hart it covers, one set of
 * return addresses, both saved in snapshots as the record "state/frames".
 */
#include <stdlib.h>
#include <string.h>

#include "uam/frames.h"
#include "uam/instrument.h"
#include "uam/guard.h"
#include "uam/machine_core.h"
#include "uam/state.h"

/* The instrument: a frame state per hart it covers, one set of return addresses. */
typedef struct frames {
    uam_instrument    base;
    uam_ret_sites    *sites;
    uam_frame_state **st;       /* per hart of the machine; NULL where not covered */
    uint32_t          n;        /* the machine's harts */
    bool              guard;
    uam_guard_action  action;
} frames;

static void bad_return(void *ctx, uam_cpu *cpu, uint64_t pc, uint64_t target)
{
    frames *f = ctx;
    const uam_guard_hit hit = { .kind = UAM_GUARD_RETURN, .name = "return", .action = f->action,
                                .cpu = cpu->index,
                                .hart = uam_cpu_brick(cpu) ? uam_cpu_brick(cpu)->name : NULL,
                                .pc = pc, .addr = target, .paddr = target };
    uam_machine_guard_report(f->base.brick.machine, &hit, false);
    if (f->action == UAM_GUARD_LOG)   /* once per address */
        uam_ret_sites_add(f->sites, target & ~uam_isa_pc_state_bits(cpu->isa));
}

static frames *of_brick(uam_brick *b) { return (frames *)(void *)b; }

/* The record "state/frames": the harts' count, each hart's frames (none where not covered), the
 * set. */
static void frames_save(uam_brick *b, uam_state_writer *w)
{
    const frames *f = of_brick(b);
    uam_state_put_u32(w, f->n);
    for (uint32_t i = 0; i < f->n; i++) {
        const uint32_t k = f->st[i] ? uam_frame_depth(f->st[i]) : 0;
        uam_state_put_u32(w, k);
        if (k)
            uam_state_put_bytes(w, f->st[i]->f + 1, sizeof(uam_frame) * k);
    }
    uam_ret_sites_save(f->sites, w);
}

static void frames_restore(uam_brick *b, uam_state_reader *r)
{
    frames *f = of_brick(b);
    const uint32_t n = uam_state_get_u32(r);
    for (uint32_t i = 0; i < n && uam_state_ok(r); i++) {
        const uint32_t k = uam_state_get_u32(r);
        uam_frame tmp[UAM_FRAME_DEPTH];
        if (k > UAM_FRAME_DEPTH) {
            uam_state_fail(r, "frames: too deep");
            return;
        }
        if (k)   /* (as saved: a hart with no frame, or not covered, has the count alone) */
            uam_state_get_bytes(r, tmp, sizeof(uam_frame) * k);
        if (i < f->n && f->st[i]) {
            memcpy(f->st[i]->f + 1, tmp, sizeof(uam_frame) * k);
            f->st[i]->top = f->st[i]->f + 1 + k;
        }
    }
    for (uint32_t i = n; i < f->n; i++)
        if (f->st[i])
            uam_frame_reset(f->st[i]);
    uam_ret_sites_load(f->sites, r);
}

/* Tracking off on the harts it covers. */
static void frames_destroy(uam_brick *b)
{
    frames *f = of_brick(b);
    for (uint32_t i = 0; f->st && i < f->n; i++) {
        if (!f->st[i])
            continue;
        uam_exec_set_frames(uam_machine_exec(b->machine, i), NULL);
        free(f->st[i]);
    }
    free(f->st);
    uam_ret_sites_destroy(f->sites);
}

static const uam_instrument_ops frames_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "frames", .save = frames_save,
               .restore = frames_restore, .destroy = frames_destroy },
};

/* The instrument as call tracking (NULL: it is not). */
static frames *frames_of(const uam_instrument *i)
{
    return i && i->brick.type == &frames_ops.brick ? (frames *)(uintptr_t)i : NULL;
}

static void apply(frames *f)
{
    for (uint32_t i = 0; i < f->n; i++)
        if (f->st[i]) {
            f->st[i]->guard = f->guard;
            f->st[i]->bad_return = bad_return;
            f->st[i]->bad_ctx = f;
        }
}

uam_instrument *uam_frames_create(uam_machine *m, const char *name, uam_brick *target)
{
    uint32_t lo, hi;
    if (!m || !uam_instrument_harts(m, target, &lo, &hi)) {
        uam_log(UAM_LOG_ERROR, "frames", "%s: no machine, or a target that is not a hart of it",
                name ? name : "frames");
        return NULL;
    }
    for (uint32_t i = lo; i < hi; i++)
        if (uam_machine_cpu(m, i)->frames) {
            uam_log(UAM_LOG_ERROR, "frames", "%s: hart %s tracks its calls already",
                    name ? name : "frames",
                    uam_brick_name(uam_hart_brick(uam_machine_hart(m, i))));
            return NULL;
        }
    frames *f = uam_instrument_new(m, name, sizeof(*f), &frames_ops, target);
    if (!f)
        return NULL;
    f->action = UAM_GUARD_STOP;
    f->n = m->nharts;
    f->sites = uam_ret_sites_create();
    f->st = calloc(f->n ? f->n : 1, sizeof(*f->st));
    bool ok = f->sites && f->st;
    for (uint32_t i = lo; ok && i < hi; i++) {
        if (!(f->st[i] = calloc(1, sizeof(*f->st[i])))) {
            ok = false;
            break;
        }
        uam_frame_state_init(f->st[i]);
        f->st[i]->sites = f->sites;
    }
    if (!ok)
        uam_log(UAM_LOG_ERROR, "frames", "%s: out of memory", name);
    /* The record goes where the stream had it: at placing time. */
    if (ok && uam_instrument_save_as(&f->base, "frames") != UAM_OK)
        ok = false;
    apply(f);
    for (uint32_t i = lo; ok && i < hi; i++)
        ok = uam_exec_set_frames(uam_machine_exec(m, i), f->st[i]) == UAM_OK;
    if (!ok) {
        uam_instrument_remove(&f->base);   /* tracking off on the harts set so far */
        return NULL;
    }
    return &f->base;
}

uam_status uam_frames_guard(uam_instrument *i, bool on, uam_guard_action action)
{
    frames *f = frames_of(i);
    if (!f || (on && action != UAM_GUARD_STOP && action != UAM_GUARD_LOG))
        return UAM_ERR_INVALID;
    f->guard = on;
    if (on)
        f->action = action;
    apply(f);
    return UAM_OK;
}

uam_status uam_frames_add_return_site(uam_instrument *i, uint64_t pc)
{
    frames *f = frames_of(i);
    if (!f)
        return UAM_ERR_INVALID;
    uam_machine *m = i->brick.machine;
    /* As each hart compares a return target: without its ISA's pc state bits. Harts of
     * one ISA add one site. */
    for (uint32_t k = 0; k < f->n; k++) {
        if (!f->st[k])
            continue;
        const uam_isa *isa = m->harts[k]->cpu->isa;
        bool seen = false;
        for (uint32_t j = 0; j < k && !seen; j++)
            seen = f->st[j] && m->harts[j]->cpu->isa == isa;
        if (!seen && !uam_ret_sites_add(f->sites, pc & ~uam_isa_pc_state_bits(isa)))
            return UAM_ERR_NOMEM;
    }
    return UAM_OK;
}

uam_frame_state *uam_frames_state(const uam_instrument *i, unsigned hart)
{
    const frames *f = frames_of(i);
    return f && hart < f->n ? f->st[hart] : NULL;
}

size_t uam_frames_backtrace(const uam_instrument *i, unsigned hart, uam_frame *out, size_t max)
{
    const uam_frame_state *s = uam_frames_state(i, hart);
    size_t k = 0;
    for (uint32_t d = s ? uam_frame_depth(s) : 0; k < d && k < max; k++)
        out[k] = *uam_frame_at(s, (uint32_t)k);
    return k;
}

static const char *name_of(uam_symbolize_fn sym, void *ctx, uint64_t pc, char *buf, size_t n)
{
    char nm[160];
    if (sym && sym(ctx, pc, nm, sizeof(nm)))
        snprintf(buf, n, "0x%llx <%s>", (unsigned long long)pc, nm);
    else
        snprintf(buf, n, "0x%llx", (unsigned long long)pc);
    return buf;
}

void uam_frames_backtrace_print(const uam_instrument *i, unsigned hart, FILE *out,
                                const char *prefix, uam_symbolize_fn sym, void *ctx)
{
    const uam_frame_state *s = uam_frames_state(i, hart);
    for (uint32_t k = 0, d = s ? uam_frame_depth(s) : 0; k < d; k++) {
        const uam_frame *fr = uam_frame_at(s, k);
        char a[200], b[200];
        if (fr->ret == UAM_FRAME_MARK)
            fprintf(out, "%s#%u interrupted at %s\n", prefix, k,
                    name_of(sym, ctx, fr->callee, a, sizeof(a)));
        else
            fprintf(out, "%s#%u %s called, returns to %s\n", prefix, k,
                    name_of(sym, ctx, fr->callee, a, sizeof(a)),
                    name_of(sym, ctx, fr->ret, b, sizeof(b)));
    }
}
