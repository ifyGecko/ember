/*
 * plug.c - The runner's --plug and --medium (plug.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/instrument.h"
#include "uam/media.h"
#include "uam/slot.h"
#include "uam/state.h"

#include "plug.h"

#define PLUGS_TYPE "uam-run,plugs"

typedef struct plug {
    uam_slot     *s;        /* --plug: this slot, to hold this device (NULL: nothing) */
    uam_device   *dev;
    uam_media    *d;        /* --medium: this drive, this store */
    uam_blockdev *bd;
    uint64_t      tick;
} plug;

typedef struct plugs {
    uam_instrument base;
    uam_clock     *clock;
    uam_timer      t;       /* a tick before list[at]'s */
    uint32_t       n, at;   /* list[at..] are still to be asked for */
    uint64_t       id;      /* of the whole list: what a snapshot was taken with */
    plug          *list;    /* by tick, those of one tick in the order given */
} plugs;

static const char *option(const plug_arg *a) { return a->medium ? "--medium" : "--plug"; }

bool plug_parse(const char *text, bool medium, plug_arg *a, char *err, size_t errlen)
{
    memset(a, 0, sizeof(*a));
    a->text = text;
    a->medium = medium;
    const char *eq = strchr(text, '='), *at = eq ? strrchr(eq, '@') : NULL;
    if (!at) {
        snprintf(err, errlen, medium ? "DRIVE=STORE@TICK, or DRIVE=@TICK to take out what is in"
                                     : "SLOT=OCCUPANT@TICK, or SLOT=@TICK to take out what is in");
        return false;
    }
    const char *slash = memchr(text, '/', (size_t)(eq - text));
    const char *place = slash ? slash + 1 : text;
    const size_t nm = slash ? (size_t)(slash - text) : 0, ns = (size_t)(eq - place),
                 nd = (size_t)(at - eq - 1);
    if (!ns || (slash && !nm) || nm >= sizeof(a->mach) || ns >= sizeof(a->place)
        || nd >= sizeof(a->item)) {
        snprintf(err, errlen, medium ? "a drive's name before '=' ([MACHINE/]DEVICE.DRIVE) and a "
                                       "medium's store after it"
                                     : "a slot's name before '=' ([MACHINE/]SLOT) and an "
                                       "occupant's after it");
        return false;
    }
    memcpy(a->mach, text, nm);
    memcpy(a->place, place, ns);
    memcpy(a->item, eq + 1, nd);
    char *end;
    a->tick = strtoull(at + 1, &end, 0);
    if (at[1] < '0' || at[1] > '9' || *end) {
        snprintf(err, errlen, "'%s' is no tick of the machine's clock", at + 1);
        return false;
    }
    return true;
}

/* Ask for every change due by tick `by`, and arm the timer for the next. The requests go
 * first: of one place's changes at two ticks in a row, the first is then made before this timer
 * asks for the second. */
static void plugs_ask(plugs *p, uint64_t by)
{
    for (; p->at < p->n && p->list[p->at].tick <= by; p->at++) {
        const plug *x = &p->list[p->at];
        if (x->d)
            uam_media_request(x->d, x->bd, x->tick);
        else
            uam_slot_request(x->s, x->dev, x->tick);
    }
    if (p->at < p->n)
        uam_clock_arm(p->clock, &p->t, p->list[p->at].tick - 1);
}

static void plugs_fire(void *ctx)
{
    plugs *p = ctx;
    plugs_ask(p, p->list[p->at].tick);   /* the timer is a tick before it */
}

static void plugs_save(uam_brick *b, uam_state_writer *w)
{
    const plugs *p = (const plugs *)(const void *)b;
    uam_state_put_u64(w, p->id);
    uam_state_put_u32(w, p->at);
    uam_state_put_timer(w, &p->t);
}

static void plugs_restore(uam_brick *b, uam_state_reader *r)
{
    plugs *p = (plugs *)(void *)b;
    if (uam_state_get_u64(r) != p->id && uam_state_ok(r)) {
        uam_state_fail(r, "the snapshot was taken with other --plug or --medium changes: resume "
                       "it with the same ones");
        return;
    }
    const uint32_t at = uam_state_get_u32(r);
    if (at > p->n) {
        uam_state_fail(r, "--plug or --medium change %u of %u", (unsigned)at, (unsigned)p->n);
        return;
    }
    p->at = at;
    uam_state_get_timer(r, &p->t);
}

static void plugs_destroy(uam_brick *b)
{
    plugs *p = (plugs *)(void *)b;
    if (p->clock)
        uam_clock_cancel(p->clock, &p->t);
    free(p->list);
}

static const uam_instrument_ops plugs_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = PLUGS_TYPE, .flags = UAM_BRICK_ALTERING,
               .save = plugs_save, .restore = plugs_restore, .destroy = plugs_destroy },
};

static uint64_t mix(uint64_t h, const void *data, size_t n)
{
    for (const uint8_t *b = data; n--; b++)
        h = (h ^ *b) * UINT64_C(0x100000001b3);
    return h;
}

static uint64_t plug_id(uint64_t h, const plug *x)
{
    const char *place = x->d ? uam_media_name(x->d) : uam_brick_name(&uam_slot_device(x->s)->brick);
    const char *item = x->bd ? uam_brick_name(&x->bd->backend.brick)
                     : x->dev ? uam_brick_name(&x->dev->brick) : "";
    uint8_t t[8];
    for (unsigned i = 0; i < 8; i++)
        t[i] = (uint8_t)(x->tick >> (8 * i));
    if (x->d)
        h = mix(h, "", 1);   /* (no slot's name begins so) */
    return mix(mix(mix(h, place, strlen(place) + 1), item, strlen(item) + 1), t, sizeof(t));
}

/* a's item is none of x's: say so, with those there are. */
static bool no_item(const plug_arg *a, const plug *x)
{
    fprintf(stderr, "uam-run: %s %s: %s is not one of %s's %s (", option(a), a->text, a->item,
            a->place, a->medium ? "media" : "occupants");
    const unsigned n = x->d ? uam_media_count(x->d) : uam_slot_noccupants(x->s);
    for (unsigned i = 0; i < n; i++)
        fprintf(stderr, "%s%s", i ? ", " : "",
                uam_brick_name(x->d ? &uam_media_at(x->d, i)->backend.brick
                                    : &uam_slot_occupant_at(x->s, i)->brick));
    fputs(")\n", stderr);
    return false;
}

static bool resolve_drive(uam_machine *m, const plug_arg *a, plug *x)
{
    x->d = uam_machine_find_media(m, a->place);
    if (!x->d) {
        fprintf(stderr, "uam-run: --medium %s: machine %s has no drive %s (", a->text,
                uam_machine_name(m), a->place);
        const uam_media *d = uam_machine_next_media(m, NULL);
        fputs(d ? "" : "it has none", stderr);
        for (const char *sep = ""; d; d = uam_machine_next_media(m, d), sep = ", ")
            fprintf(stderr, "%s%s", sep, uam_media_name(d));
        fputs(")\n", stderr);
        return false;
    }
    return !a->item[0] || (x->bd = uam_media_find(x->d, a->item)) || no_item(a, x);
}

/* What a names in m. false after saying why. */
static bool resolve(uam_machine *m, const plug_arg *a, plug *x)
{
    x->tick = a->tick;
    if (a->medium)
        return resolve_drive(m, a, x);
    uam_brick *b = uam_machine_find(m, a->place);
    x->s = b ? uam_device_slot(uam_brick_device(b)) : NULL;
    if (!x->s) {
        fprintf(stderr, "uam-run: --plug %s: %s %s in machine %s\n", a->text, a->place,
                b ? "is not a slot" : "names nothing", uam_machine_name(m));
        return false;
    }
    return !a->item[0] || (x->dev = uam_slot_find(x->s, a->item)) || no_item(a, x);
}

static bool mine(const uam_machine *m, const plug_arg *a)
{
    return !a->mach[0] || !strcmp(a->mach, uam_machine_name(m));
}

static bool place(uam_machine *m, const plug_arg *args, unsigned n, bool resumed)
{
    plugs *p = uam_instrument_new(m, "plugs", sizeof(*p), &plugs_ops, NULL);
    if (!p)
        return false;
    p->clock = uam_machine_clock(m);
    p->id = UINT64_C(0xcbf29ce484222325);
    uam_timer_init(&p->t, plugs_fire, p);
    if (!(p->list = calloc(n, sizeof(*p->list)))
        || uam_instrument_save_as(&p->base, "plugs") != UAM_OK) {
        fprintf(stderr, "uam-run: --plug, --medium: out of memory\n");
        return false;
    }
    const uint64_t now = uam_clock_now(p->clock);
    for (unsigned i = 0; i < n; i++) {
        plug x = { 0 };
        if (!mine(m, &args[i]))
            continue;
        if (!resolve(m, &args[i], &x))
            return false;
        if (resumed && x.tick <= now) {
            fprintf(stderr, "uam-run: %s %s: the snapshot is past it, at tick %llu: left out\n",
                    option(&args[i]), args[i].text, (unsigned long long)now);
            continue;
        }
        uint32_t k = p->n++;
        for (; k && p->list[k - 1].tick > x.tick; k--)
            p->list[k] = p->list[k - 1];
        p->list[k] = x;
    }
    for (uint32_t i = 0; i < p->n; i++)
        p->id = plug_id(p->id, &p->list[i]);
    plugs_ask(p, now + 1);
    return true;
}

/* Whether machine k's part of the snapshot holds the instrument. */
static bool held(const uam_world_snapshot *ws, const uam_snapshot *one, unsigned k)
{
    const uam_snapshot *s = ws ? uam_world_snapshot_machine(ws, k) : one;
    uam_snapshot_brick b;
    for (uint32_t i = 0; s && uam_snapshot_brick_at(s, i, &b); i++)
        if (!strcmp(b.type, PLUGS_TYPE))
            return true;
    return false;
}

bool plugs_place(uam_world *w, const plug_arg *args, unsigned n, plug_when when,
                 const uam_world_snapshot *ws, const uam_snapshot *one)
{
    for (unsigned k = 0; k < uam_world_nmachines(w); k++) {
        uam_machine *m = uam_world_machine(w, k);
        bool any = false;
        for (unsigned i = 0; i < n && !any; i++)
            any = mine(m, &args[i]);
        if (any && (when == PLUG_FRESH || held(ws, one, k) == (when == PLUG_BEFORE))
            && !place(m, args, n, when == PLUG_AFTER))
            return false;
    }
    return true;
}
