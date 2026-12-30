/*
 * input_tool.c - Input a tool or a program enters into an input stream (uam/input.h, "From a
 * tool"; REDESIGN 26.6), and the stream nothing else feeds (type "input-tool").
 *
 * An entry comes in at the taking machine's time plus one, in UAM_TIMER_ORDER_INPUT, from a
 * host's timer: the path of a change from outside (change.c), whose rules it shares (no
 * snapshot holds it, a restore drops it, a machine asleep in a world is woken for it first).
 * Under a recorder the stream's gate keeps it instead (record.c), whose timer has the same
 * tick and class, so that the run is the one without a recorder.
 *
 * A timer is armed only for what the stream has room for: at the entry, as one comes in and
 * leaves something behind, and as the frontend takes some, so that what is over comes in at
 * ticks the guest's run decides, never at a poll of the host's. Under a recorder that is a
 * rule (record.c, arm_if_room): a timer that entered nothing would end the turns of harts in
 * rounds where the log tells nobody.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/input.h"
#include "uam/machine_core.h"
#include "uam/record.h"

/* What a tool entered into a stream and has not come in, the recorder's keeping aside. */
struct uam_input_tool {
    uam_input   *in;
    uam_machine *m;          /* whose device took the stream; on its list */
    uam_timer    t;          /* a host's: in no snapshot, no other timer's rank counts it */
    uint64_t     due;
    uint8_t     *buf;        /* events, encoded, in the order entered */
    size_t       len, cap;
    bool         waits;      /* m is parked: armed, or given the recorder, once it is woken */
    bool         firing;     /* the timer's entry is passing: its bytes are in buf still */
    uam_input_tool *next;
};

/* ---- its place on the machine ---------------------------------------------------------------- */

static size_t room_of(const uam_input *in)
{
    return (size_t)(UAM_INPUT_QUEUE - in->q_len) * UAM_INPUT_EVENT_SIZE;
}

/* The timer armed for what is kept, if the stream has room for some of it. */
static void arm_if_room(uam_input_tool *k)
{
    if (k->t.armed || k->waits || k->firing || !k->len || !room_of(k->in))
        return;
    k->due = uam_clock_now(&k->m->clock) + 1;
    uam_clock_arm(&k->m->clock, &k->t, k->due);
}

static void tool_fire(void *ctx)
{
    uam_input_tool *k = ctx;
    size_t n = room_of(k->in);   /* (a script may have filled it since: then later) */
    n = n < k->len ? n : k->len;
    if (n) {
        k->firing = true;
        const size_t got = uam_stream_input(&k->in->backend, k->due, k->buf, n);
        k->firing = false;
        k->len -= got;
        memmove(k->buf, k->buf + got, k->len);
    }
    arm_if_room(k);
}

static bool keep(uam_input_tool *k, const void *data, size_t len)
{
    if (k->len + len > k->cap) {
        size_t cap = k->cap ? k->cap : 256;
        while (cap < k->len + len)
            cap *= 2;
        uint8_t *nb = realloc(k->buf, cap);
        if (!nb)
            return false;
        k->buf = nb;
        k->cap = cap;
    }
    memcpy(k->buf + k->len, data, len);
    k->len += len;
    return true;
}

/* The stream's keeping, on machine m's list; NULL: out of memory. */
static uam_input_tool *tool_of(uam_input *in, uam_machine *m)
{
    if (in->tool)
        return in->tool;
    uam_input_tool *k = calloc(1, sizeof(*k));
    if (!k)
        return NULL;
    k->in = in;
    k->m = m;
    uam_timer_init(&k->t, tool_fire, k);
    k->t.host = true;
    k->t.order = UAM_TIMER_ORDER_INPUT;
    uam_input_tool **at = &m->tools;
    while (*at)
        at = &(*at)->next;
    *at = k;
    return in->tool = k;
}

static const uam_input_ops tool_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "input-tool" } },
};

uam_input *uam_input_tool_open(uam_world *w, const char *name)
{
    return uam_input_new(w, name, sizeof(uam_input), &tool_ops);
}

bool uam_input_tool_feeds_(const uam_input *in)
{
    return in->ops == &tool_ops && in->backend.taker
           && !(in->backend.gate && in->backend.gate->replay);
}

void uam_input_tool_taken_(uam_input *in)
{
    uam_machine *m = in->backend.taker ? in->backend.taker->machine : NULL;
    if (in->tool && in->tool->m != m)
        uam_input_tool_gone_(in);
    /* From here on its machine is one a tool may reach (turn_runner.c, wake). */
    if (m && in->ops == &tool_ops && !tool_of(in, m))
        uam_log(UAM_LOG_ERROR, "input", "/%s: out of memory", in->backend.brick.name);
}

void uam_input_tool_gone_(uam_input *in)
{
    uam_input_tool *k = in->tool;
    if (!k)
        return;
    uam_input_forget_(in);
    for (uam_input_tool **at = &k->m->tools; *at; at = &(*at)->next)
        if (*at == k) {
            *at = k->next;
            break;
        }
    in->tool = NULL;
    free(k->buf);
    free(k);
}

void uam_input_forget_(uam_input *in)
{
    uam_input_tool *k = in->tool;
    if (!k)
        return;
    uam_clock_cancel(&k->m->clock, &k->t);
    k->len = 0;
    k->waits = false;
}

void uam_input_tool_room_(uam_input *in)
{
    uam_input_tool *k = in->tool;
    if (k->len)
        arm_if_room(k);
    const struct uam_stream_gate *g = in->backend.gate;
    if (g && g->kept && !g->entering)
        uam_gate_poll_(&in->backend);
}

size_t uam_input_tool_kept_(const uam_input *in, const uint8_t **data, uint64_t *due,
                            bool *waits)
{
    const uam_input_tool *k = in->tool;
    if (!k || !k->len)
        return 0;
    *data = k->buf;
    *due = k->t.armed ? k->due : UINT64_MAX;
    *waits = k->waits;
    return k->len;
}

bool uam_input_tool_back_(uam_input *in, const void *data, size_t len, uint64_t due)
{
    uam_input_tool *k = in->tool;
    const size_t had = k->len;
    if (!keep(k, data, len))
        return false;
    if (had) {   /* entered later: it waits for the machine to be woken */
        memmove(k->buf + len, k->buf, had);
        memcpy(k->buf, data, len);
    }
    if (due != UINT64_MAX && !k->waits) {
        k->due = due;
        uam_clock_arm(&k->m->clock, &k->t, due);
    }
    return true;
}

/* ---- a machine asleep in a world (change.c) ------------------------------------------------ */

bool uam_machine_tools_wait_(const uam_machine *m)
{
    for (const uam_input_tool *k = m->tools; k; k = k->next)
        if (k->waits)
            return true;
    return false;
}

void uam_machine_tools_woken_(uam_machine *m)
{
    for (uam_input_tool *k = m->tools; k; k = k->next) {
        if (!k->waits)
            continue;
        k->waits = false;
        if (k->in->backend.gate) {   /* recorded: the recorder's to enter from here */
            const size_t n = k->len;
            k->len = 0;
            uam_stream_input(&k->in->backend, uam_clock_now(&m->clock), k->buf, n);
        } else {
            arm_if_room(k);
        }
    }
}

/* ---- entering -------------------------------------------------------------------------------- */

size_t uam_input_asked(const uam_input *in, uint64_t *tick)
{
    uint64_t due = UINT64_MAX;
    size_t n = 0;
    if (in && in->tool && in->tool->len) {
        n = in->tool->len;
        due = in->tool->t.armed ? in->tool->due : UINT64_MAX;
    }
    const struct uam_stream_gate *g = in ? in->backend.gate : NULL;
    if (g && !g->replay && g->kept) {   /* (before what waits for the machine to be woken) */
        n += g->kept;
        due = uam_gate_due_(&in->backend);
    }
    if (n && tick)
        *tick = due;
    return n / UAM_INPUT_EVENT_SIZE;
}

bool uam_input_refuses(const uam_input *in, char *why, size_t n)
{
    const char *nm = in->backend.brick.name;
    const uam_world *w = in->backend.world;
    const uam_brick *by = in->backend.taker;
    char what[256];
    if (!uam_world_sealed(w))
        snprintf(why, n, "/%s: input from a tool before the world is sealed", nm);
    else if (!by || !by->machine)
        snprintf(why, n, "/%s: no device of a machine takes it", nm);
    else if (w->runner && w->runner->thr)
        snprintf(why, n, "/%s: input from a tool on threads is refused, as live input is (the "
                 "turn runner takes it)", nm);
    else if (w->rec && uam_record_no_tool_(&in->backend, what, sizeof(what)))
        snprintf(why, n, "/%s: %s", nm, what);
    else
        return false;
    return true;
}

/* One event into the stream of a machine alone in its world, a recorder keeping its input and
 * nothing before it: the common entry of a recorded session, without the general way's looks. */
static bool one_recorded(uam_input *in, const uam_input_event *ev, uint64_t *tick)
{
    const struct uam_stream_gate *g = in->backend.gate;
    const uam_world *w = in->backend.world;
    if (!g || g->replay || g->kept || !in->tool || in->tool->len || w->n != 1
        || (w->runner && w->runner->thr) || in->q_len == UAM_INPUT_QUEUE)
        return false;
    uint8_t b[UAM_INPUT_EVENT_SIZE];
    uam_input_encode(ev, 1, b);
    uam_machine_touch_(in->tool->m);
    if (!uam_gate_input_(&in->backend, 0, b, sizeof(b)))
        return false;
    if (tick)
        *tick = uam_gate_due_(&in->backend);
    return true;
}

uam_status uam_input_enter(uam_input *in, const uam_input_event *ev, size_t n, uint64_t *tick)
{
    if (!in || !ev || !n)
        return UAM_ERR_INVALID;
    const char *nm = in->backend.brick.name;
    for (size_t i = 0; i < n; i++)
        if (ev[i].kind < UAM_INPUT_KEY || ev[i].kind > UAM_INPUT_AXIS) {
            uam_log(UAM_LOG_ERROR, "input", "/%s: event %zu of a tool's %zu is of no kind (%u)",
                    nm, i + 1, n, ev[i].kind);
            return UAM_ERR_INVALID;
        }
    if (n == 1 && one_recorded(in, ev, tick))
        return UAM_OK;
    char why[320];
    if (uam_input_refuses(in, why, sizeof(why))) {
        uam_log(UAM_LOG_ERROR, "input", "%s", why);
        return uam_world_sealed(in->backend.world) && in->backend.taker ? UAM_ERR_ILLEGAL
                                                                        : UAM_ERR_INVALID;
    }
    uam_machine *m = in->backend.taker->machine;
    uint8_t few[64 * UAM_INPUT_EVENT_SIZE], *b = few;
    uam_input_tool *k = tool_of(in, m);
    if (!k || (n > 64 && !(b = malloc(n * UAM_INPUT_EVENT_SIZE)))) {
        uam_log(UAM_LOG_ERROR, "input", "/%s: out of memory", nm);
        return UAM_ERR_NOMEM;
    }
    const size_t len = uam_input_encode(ev, n, b);
    /* It comes in at the timer's tick if what was asked for before leaves room for it. */
    const bool behind = uam_input_asked(in, NULL) * UAM_INPUT_EVENT_SIZE >= room_of(in);
    uam_machine_touch_(m);   /* a restore drops it, so it must reach this machine */
    if (in->backend.world->n > 1)
        m->run.host_input = true;   /* as a console's: its idle, or the world's runner, looks */
    uint64_t due = UINT64_MAX;
    bool kept;
    if (uam_world_machine_parked_(m)) {
        kept = keep(k, b, len);   /* its time stands behind the others': woken first */
        k->waits |= kept;
    } else if (in->backend.gate) {
        kept = uam_stream_input(&in->backend, uam_clock_now(&m->clock), b, len) == len;
        due = uam_gate_due_(&in->backend);
    } else if ((kept = keep(k, b, len))) {
        arm_if_room(k);
        due = k->t.armed ? k->due : UINT64_MAX;
    }
    if (b != few)
        free(b);
    if (!kept) {
        uam_log(UAM_LOG_ERROR, "input", "/%s: out of memory", nm);
        return UAM_ERR_NOMEM;
    }
    if (tick)
        *tick = behind ? UINT64_MAX : due;
    return UAM_OK;
}
