/*
 * instrument.c - Instruments: bricks placed on a hart, a space or the whole machine, at
 * any time (uam/instrument.h).
 *
 * The machine keeps them in an array of its own, in the order placed, apart from the
 * bricks sealing lists, each with the record its state is saved as. Placing or removing
 * one that may alter the guest drops the restore's cached check (snapshot.c), so that the
 * next restore compares the altering instruments again.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/instrument.h"
#include "uam/machine_core.h"

static const uam_instrument_ops *ops_of(const uam_instrument *i)
{
    return (const uam_instrument_ops *)(const void *)i->brick.type;
}

/* Whether instances of the type may alter the guest (always, or per instance). */
static bool may_alter(const uam_instrument *i)
{
    return (i->brick.type->flags & UAM_BRICK_ALTERING) || ops_of(i)->altering;
}

bool uam_instrument_altering(const uam_instrument *i)
{
    if (i->brick.type->flags & UAM_BRICK_ALTERING)
        return true;
    return ops_of(i)->altering && ops_of(i)->altering(i);
}

uam_brick *uam_instrument_target(const uam_instrument *i) { return i->target; }

unsigned uam_machine_ninstruments(const uam_machine *m) { return m->n_instr; }

uam_instrument *uam_machine_instrument_at(const uam_machine *m, unsigned i)
{
    return i < m->n_instr ? m->instr[i].i : NULL;
}

uam_instrument *uam_machine_find_instrument(const uam_machine *m, const char *name)
{
    for (uint32_t k = 0; name && k < m->n_instr; k++)
        if (!strcmp(m->instr[k].i->brick.name, name))
            return m->instr[k].i;
    return NULL;
}

uam_instrument *uam_machine_find_instrument_type(const uam_machine *m, const char *type)
{
    for (uint32_t k = 0; type && k < m->n_instr; k++) {
        const char *t = m->instr[k].i->brick.type->type;
        if (t && !strcmp(t, type))
            return m->instr[k].i;
    }
    return NULL;
}

bool uam_instrument_harts(const uam_machine *m, const uam_brick *target, uint32_t *lo,
                          uint32_t *hi)
{
    if (!target) {
        *lo = 0;
        *hi = m->nharts;
        return true;
    }
    if (target->machine != m || target->type->kind != UAM_KIND_HART)
        return false;
    *lo = uam_hart_index((const uam_hart *)(const void *)target);
    *hi = *lo + 1;
    return true;
}

bool uam_machine_harts_instrumented(const uam_machine *m)
{
    for (uint32_t k = 0; k < m->n_instr; k++) {
        const uam_brick *t = m->instr[k].i->target;
        if (!t || t->type->kind == UAM_KIND_HART)
            return true;
    }
    return false;
}

bool uam_instrument_unrepeatable(const uam_instrument *i)
{
    return may_alter(i) && i->brick.type->flags & UAM_BRICK_NONDETERMINISTIC;
}

void *uam_instrument_new(uam_machine *m, const char *name, size_t size,
                         const uam_instrument_ops *ops, uam_brick *target)
{
    const char *type = ops && ops->brick.type ? ops->brick.type : "?";
    if (!m)
        return NULL;
    const char *mname = uam_machine_name(m);
    if (!ops || ops->brick.kind != UAM_KIND_INSTRUMENT || size < sizeof(uam_instrument)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing %s \"%s\" in %s: not an instrument's type",
                type, name ? name : "", mname);
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing instrument %s \"%s\" in %s: a name is "
                "[a-z0-9_.-]+", type, name ? name : "", mname);
        return NULL;
    }
    const uam_brick *o = uam_machine_find(m, name);
    if (o) {
        uam_log(UAM_LOG_ERROR, "machine", "placing instrument %s \"%s\" in %s: the name is "
                "taken by %s %s", type, name, mname, uam_kind_name(o->type->kind),
                o->type->type ? o->type->type : "?");
        return NULL;
    }
    if (target && (target->machine != m || (target->type->kind != UAM_KIND_HART
                                            && target->type->kind != UAM_KIND_SPACE))) {
        uam_log(UAM_LOG_ERROR, "machine", "placing instrument %s \"%s\" in %s: its target %s "
                "\"%s\" is not a hart or an address space of %s", type, name, mname,
                uam_kind_name(target->type->kind), target->name ? target->name : "", mname);
        return NULL;
    }
    if (m->n_instr == m->cap_instr) {
        uint32_t ncap = m->cap_instr ? 2 * m->cap_instr : 8;
        uam_instr_slot *v = realloc(m->instr, sizeof(*v) * ncap);
        if (!v) {
            uam_log(UAM_LOG_ERROR, "machine", "placing instrument %s \"%s\" in %s: out of memory",
                    type, name, mname);
            return NULL;
        }
        m->instr = v;
        m->cap_instr = ncap;
    }
    const size_t nlen = strlen(name) + 1;
    uam_instrument *i = calloc(1, size + nlen);
    if (!i) {
        uam_log(UAM_LOG_ERROR, "machine", "placing instrument %s \"%s\" in %s: out of memory",
                type, name, mname);
        return NULL;
    }
    char *copy = (char *)i + size;
    memcpy(copy, name, nlen);
    i->brick.type = &ops->brick;
    i->brick.name = copy;
    i->brick.machine = m;
    i->target = target;
    m->instr[m->n_instr++] = (uam_instr_slot){ .i = i };
    if (may_alter(i))
        uam_machine_drop_restore_cache(m);
    return i;
}

static void save_thunk(void *ctx, uam_state_writer *w)
{
    uam_instrument *i = ctx;
    i->brick.type->save(&i->brick, w);
}

static void restore_thunk(void *ctx, uam_state_reader *r)
{
    uam_instrument *i = ctx;
    i->brick.type->restore(&i->brick, r);
}

static uam_instr_slot *slot_of(const uam_instrument *i)
{
    uam_machine *m = i->brick.machine;
    for (uint32_t k = 0; k < m->n_instr; k++)
        if (m->instr[k].i == i)
            return &m->instr[k];
    return NULL;
}

uam_status uam_instrument_save_as(uam_instrument *i, const char *record)
{
    uam_machine *m = i->brick.machine;
    uam_instr_slot *s = slot_of(i);
    const char *type = i->brick.type->type ? i->brick.type->type : "?";
    if (!s || !record || !i->brick.type->save || !i->brick.type->restore || s->record) {
        uam_log(UAM_LOG_ERROR, "machine", "instrument %s \"%s\": %s", type, i->brick.name,
                s && s->record ? "its state has a record already"
                               : "no record, or no save and restore ops to keep state with");
        return UAM_ERR_INVALID;
    }
    char *copy = strdup(record);
    if (!copy)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_state(m, record, save_thunk, restore_thunk, i);
    if (st != UAM_OK) {
        if (st == UAM_ERR_INVALID)
            uam_log(UAM_LOG_ERROR, "machine", "instrument %s \"%s\": the machine has state %s "
                    "already", type, i->brick.name, record);
        free(copy);
        return st;
    }
    s->record = copy;
    return UAM_OK;
}

void uam_instrument_remove(uam_instrument *i)
{
    if (!i)
        return;
    uam_machine *m = i->brick.machine;
    uam_instr_slot *s = slot_of(i);
    if (!s)
        return;
    if (s->record) {
        uam_machine_remove_state(m, s->record);
        free(s->record);
    }
    const uint32_t k = (uint32_t)(s - m->instr);
    memmove(&m->instr[k], &m->instr[k + 1], sizeof(*m->instr) * (m->n_instr - k - 1));
    m->n_instr--;
    if (may_alter(i))
        uam_machine_drop_restore_cache(m);
    if (i->brick.type->destroy)
        i->brick.type->destroy(&i->brick);
    free(i);
}

void uam_machine_instruments_reset(uam_machine *m)
{
    for (uint32_t k = 0; k < m->n_instr; k++) {
        uam_instrument *i = m->instr[k].i;
        if (i->brick.type->reset)
            i->brick.type->reset(&i->brick, UAM_RESET_SYSTEM);
    }
}

void uam_machine_instruments_fini(uam_machine *m)
{
    while (m->n_instr)
        uam_instrument_remove(m->instr[m->n_instr - 1].i);
    free(m->instr);
    m->instr = NULL;
    m->cap_instr = 0;
}
