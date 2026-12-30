/*
 * input.c - Input stream plumbing shared by every source (uam/input.h): the events'
 * encoding, ember's key names, the queue a frontend takes from. No host I/O here.
 */
#include <string.h>

#include "uam/input.h"
#include "uam/machine_core.h"

/* ---- keys ---------------------------------------------------------------------------------- */

static const char *const key_names[UAM_KEY_COUNT] = {
    [UAM_KEY_A] = "a", [UAM_KEY_B] = "b", [UAM_KEY_C] = "c", [UAM_KEY_D] = "d",
    [UAM_KEY_E] = "e", [UAM_KEY_F] = "f", [UAM_KEY_G] = "g", [UAM_KEY_H] = "h",
    [UAM_KEY_I] = "i", [UAM_KEY_J] = "j", [UAM_KEY_K] = "k", [UAM_KEY_L] = "l",
    [UAM_KEY_M] = "m", [UAM_KEY_N] = "n", [UAM_KEY_O] = "o", [UAM_KEY_P] = "p",
    [UAM_KEY_Q] = "q", [UAM_KEY_R] = "r", [UAM_KEY_S] = "s", [UAM_KEY_T] = "t",
    [UAM_KEY_U] = "u", [UAM_KEY_V] = "v", [UAM_KEY_W] = "w", [UAM_KEY_X] = "x",
    [UAM_KEY_Y] = "y", [UAM_KEY_Z] = "z",
    [UAM_KEY_0] = "0", [UAM_KEY_1] = "1", [UAM_KEY_2] = "2", [UAM_KEY_3] = "3",
    [UAM_KEY_4] = "4", [UAM_KEY_5] = "5", [UAM_KEY_6] = "6", [UAM_KEY_7] = "7",
    [UAM_KEY_8] = "8", [UAM_KEY_9] = "9",
    [UAM_KEY_SPACE] = "space", [UAM_KEY_ENTER] = "enter", [UAM_KEY_TAB] = "tab",
    [UAM_KEY_BACKSPACE] = "backspace", [UAM_KEY_ESCAPE] = "escape",
    [UAM_KEY_APOSTROPHE] = "apostrophe", [UAM_KEY_COMMA] = "comma", [UAM_KEY_MINUS] = "minus",
    [UAM_KEY_PERIOD] = "period", [UAM_KEY_SLASH] = "slash", [UAM_KEY_SEMICOLON] = "semicolon",
    [UAM_KEY_EQUAL] = "equal", [UAM_KEY_LEFT_BRACKET] = "left-bracket",
    [UAM_KEY_BACKSLASH] = "backslash", [UAM_KEY_RIGHT_BRACKET] = "right-bracket",
    [UAM_KEY_GRAVE] = "grave", [UAM_KEY_EXTRA_BACKSLASH] = "extra-backslash",
    [UAM_KEY_LEFT_SHIFT] = "left-shift", [UAM_KEY_RIGHT_SHIFT] = "right-shift",
    [UAM_KEY_LEFT_CTRL] = "left-ctrl", [UAM_KEY_RIGHT_CTRL] = "right-ctrl",
    [UAM_KEY_LEFT_ALT] = "left-alt", [UAM_KEY_RIGHT_ALT] = "right-alt",
    [UAM_KEY_LEFT_META] = "left-meta", [UAM_KEY_RIGHT_META] = "right-meta",
    [UAM_KEY_CAPS_LOCK] = "caps-lock", [UAM_KEY_NUM_LOCK] = "num-lock",
    [UAM_KEY_SCROLL_LOCK] = "scroll-lock",
    [UAM_KEY_F1] = "f1", [UAM_KEY_F2] = "f2", [UAM_KEY_F3] = "f3", [UAM_KEY_F4] = "f4",
    [UAM_KEY_F5] = "f5", [UAM_KEY_F6] = "f6", [UAM_KEY_F7] = "f7", [UAM_KEY_F8] = "f8",
    [UAM_KEY_F9] = "f9", [UAM_KEY_F10] = "f10", [UAM_KEY_F11] = "f11", [UAM_KEY_F12] = "f12",
    [UAM_KEY_UP] = "up", [UAM_KEY_DOWN] = "down", [UAM_KEY_LEFT] = "left",
    [UAM_KEY_RIGHT] = "right", [UAM_KEY_INSERT] = "insert", [UAM_KEY_DELETE] = "delete",
    [UAM_KEY_HOME] = "home", [UAM_KEY_END] = "end", [UAM_KEY_PAGE_UP] = "page-up",
    [UAM_KEY_PAGE_DOWN] = "page-down", [UAM_KEY_PRINT_SCREEN] = "print-screen",
    [UAM_KEY_PAUSE] = "pause", [UAM_KEY_MENU] = "menu",
    [UAM_KEY_KP_0] = "kp-0", [UAM_KEY_KP_1] = "kp-1", [UAM_KEY_KP_2] = "kp-2",
    [UAM_KEY_KP_3] = "kp-3", [UAM_KEY_KP_4] = "kp-4", [UAM_KEY_KP_5] = "kp-5",
    [UAM_KEY_KP_6] = "kp-6", [UAM_KEY_KP_7] = "kp-7", [UAM_KEY_KP_8] = "kp-8",
    [UAM_KEY_KP_9] = "kp-9", [UAM_KEY_KP_PERIOD] = "kp-period", [UAM_KEY_KP_PLUS] = "kp-plus",
    [UAM_KEY_KP_MINUS] = "kp-minus", [UAM_KEY_KP_MULTIPLY] = "kp-multiply",
    [UAM_KEY_KP_DIVIDE] = "kp-divide", [UAM_KEY_KP_ENTER] = "kp-enter",
};

const char *uam_key_name(unsigned code)
{
    return code < UAM_KEY_COUNT ? key_names[code] : NULL;
}

uam_key uam_key_from_name(const char *name)
{
    for (unsigned k = 1; name && k < UAM_KEY_COUNT; k++)
        if (key_names[k] && !strcmp(key_names[k], name))
            return (uam_key)k;
    return UAM_KEY_NONE;
}

/* ---- the encoding -------------------------------------------------------------------------- */

size_t uam_input_encode(const uam_input_event *ev, size_t n, uint8_t *out)
{
    for (size_t i = 0; i < n; i++, out += UAM_INPUT_EVENT_SIZE) {
        /* (one word, which the compiler stores whole: it is copied whole next) */
        const uint64_t v = ev[i].device | (uint64_t)ev[i].kind << 8 | (uint64_t)ev[i].code << 16
                         | (uint64_t)(uint32_t)ev[i].value << 32;
        out[0] = (uint8_t)v;
        out[1] = (uint8_t)(v >> 8);
        out[2] = (uint8_t)(v >> 16);
        out[3] = (uint8_t)(v >> 24);
        out[4] = (uint8_t)(v >> 32);
        out[5] = (uint8_t)(v >> 40);
        out[6] = (uint8_t)(v >> 48);
        out[7] = (uint8_t)(v >> 56);
    }
    return n * UAM_INPUT_EVENT_SIZE;
}

static bool kind_valid(uint8_t kind)
{
    return kind >= UAM_INPUT_KEY && kind <= UAM_INPUT_AXIS;
}

size_t uam_input_decode(const void *data, size_t len, uam_input_event *out, size_t max)
{
    const uint8_t *p = data;
    size_t n = 0;
    for (; n < max && len >= UAM_INPUT_EVENT_SIZE && kind_valid(p[1]);
         n++, p += UAM_INPUT_EVENT_SIZE, len -= UAM_INPUT_EVENT_SIZE) {
        const uint32_t v = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16
                         | (uint32_t)p[7] << 24;
        out[n].device = p[0];
        out[n].kind = p[1];
        out[n].code = (uint16_t)(p[2] | p[3] << 8);
        /* two's complement, whatever the host's conversion of an unsigned value does */
        out[n].value = v <= INT32_MAX ? (int32_t)v : -(int32_t)(~v) - 1;
    }
    return n;
}

/* The bytes of the whole events of no invalid kind at the start of data (uam_stream_input
 * takes no more than these of an input stream: backend.c). */
size_t uam_input_valid_(const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t n = 0;
    while (len - n >= UAM_INPUT_EVENT_SIZE && kind_valid(p[n + 1]))
        n += UAM_INPUT_EVENT_SIZE;
    return n;
}

/* ---- the queue ------------------------------------------------------------------------------ */

/* Hand queued events to the frontend, as many as it takes. */
static void deliver(uam_input *in)
{
    if (!in->receive || in->held)
        return;
    while (in->q_len) {
        size_t room = in->can_receive ? in->can_receive(in->fe_ctx) : in->q_len;
        if (!room)
            return;
        size_t chunk = UAM_INPUT_QUEUE - in->q_head;   /* contiguous run */
        if (chunk > in->q_len)
            chunk = in->q_len;
        if (chunk > room)
            chunk = room;
        const uam_input_event *p = in->q + in->q_head;
        in->q_head = (in->q_head + (unsigned)chunk) % UAM_INPUT_QUEUE;
        in->q_len -= (unsigned)chunk;
        in->receive(in->fe_ctx, p, chunk);
    }
}

/* A source without a descriptor goes on (a script), where it may read. */
static void source_runs(uam_input *in)
{
    if (!in->ops->fd && in->ops->poll && !in->held && in->q_len < UAM_INPUT_QUEUE
        && uam_gate_reads_(&in->backend))
        in->ops->poll(in);
}

void uam_input_set_frontend(uam_input *in, size_t (*can_receive)(void *ctx),
                            void (*receive)(void *ctx, const uam_input_event *ev, size_t n),
                            void *ctx)
{
    if (!in)
        return;
    in->can_receive = can_receive;
    in->receive = receive;
    in->fe_ctx = ctx;
    /* A device sets its frontend in its seal op: it takes the stream. */
    in->backend.taker = receive ? uam_backend_sealing(&in->backend) : NULL;
    if (receive) {
        uam_input_tool_taken_(in);
        source_runs(in);
    } else if (in->tool) {
        uam_input_tool_gone_(in);
    }
    deliver(in);
}

void uam_input_accept_input(uam_input *in)
{
    if (!in)
        return;
    source_runs(in);
    deliver(in);
    if (in->tool)
        uam_input_tool_room_(in);
}

size_t uam_input_enter_(uam_input *in, uint64_t time, const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t n = 0;
    while (len - n >= UAM_INPUT_EVENT_SIZE && in->q_len < UAM_INPUT_QUEUE) {
        uam_input_event ev;
        if (!uam_input_decode(p + n, UAM_INPUT_EVENT_SIZE, &ev, 1))
            break;
        in->q[(in->q_head + in->q_len) % UAM_INPUT_QUEUE] = ev;
        in->q_len++;
        n += UAM_INPUT_EVENT_SIZE;
    }
    if (n && in->backend.observers.live)
        uam_stream_observe_(&in->backend, time, p, n);
    deliver(in);
    return n;
}

size_t uam_input_push(uam_input *in, const uam_input_event *ev, size_t n)
{
    if (!in || !n)
        return 0;
    uint8_t buf[64 * UAM_INPUT_EVENT_SIZE];
    size_t done = 0;
    while (done < n) {
        size_t k = n - done;
        if (k > 64)
            k = 64;
        uam_input_encode(ev + done, k, buf);
        const size_t got = uam_stream_input(&in->backend, uam_backend_now(&in->backend), buf,
                                            k * UAM_INPUT_EVENT_SIZE) / UAM_INPUT_EVENT_SIZE;
        done += got;
        if (got < k)
            break;
    }
    return done;
}

size_t uam_input_room(const uam_input *in)
{
    return in && uam_gate_reads_(&in->backend) ? UAM_INPUT_QUEUE - in->q_len : 0;
}

void uam_input_hold(uam_input *in, bool hold)
{
    if (!in)
        return;
    in->held = hold;
    if (!hold)
        uam_input_accept_input(in);   /* a script begins or goes on, then delivers */
}

int uam_input_fd(uam_input *in)
{
    /* Under a recorder keeping input, or a replayer: nothing to wait for (record.h). */
    return in && in->ops->fd && uam_gate_reads_(&in->backend) ? in->ops->fd(in) : -1;
}

void uam_input_poll(uam_input *in)
{
    /* (a stream only a tool feeds has nothing to read: a poll, which the host times, does
     * nothing to it) */
    if (!in || (in->tool && !in->ops->poll))
        return;
    if (in->backend.gate)
        uam_gate_poll_(&in->backend);
    /* Only read more from the host when there is room to keep it. */
    if (in->ops->poll && in->q_len < UAM_INPUT_QUEUE && uam_gate_reads_(&in->backend))
        in->ops->poll(in);
    deliver(in);
}
