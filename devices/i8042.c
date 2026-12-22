/*
 * i8042.c - 8042-compatible PS/2 controller, keyboard and mouse
 * (uam/dev/i8042.h).
 *
 * The controller's output buffer is a queue of bytes, each tagged with the
 * device it came from (keyboard, mouse or the controller itself); the status
 * register shows its head. Keyboard bytes are translated to scan-code set 1
 * as they enter the queue while configuration bit 6 is set, as the 8042
 * does. IRQ 1 / IRQ 12 follow the head byte and the configuration's
 * interrupt enables.
 *
 * Key and pointer events of an input stream (uam/input.h), when the board gives one
 * (uam_i8042_take_input): each key as its set-2 scan codes through the keyboard, buttons
 * and motion as the mouse's 3-byte movement reports; without one, none of it runs and the
 * state saved is as before.
 *
 * Register names for tools: a names-only table (uam/regs.h, UAM_REGS_DESCRIBE) per port
 * through the `regs` op; the decode below does not use it. What a data byte means (a
 * controller command's parameter, a keyboard or mouse command) is not named.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/i8042.h"
#include "uam/input.h"
#include "uam/regs.h"

#define QUEUE 64u

enum { SRC_CTRL, SRC_KBD, SRC_AUX };
enum { CFG_KBD_INT = 0x01, CFG_AUX_INT = 0x02, CFG_SYS = 0x04, CFG_KBD_OFF = 0x10,
       CFG_AUX_OFF = 0x20, CFG_XLAT = 0x40 };
enum { ST_OBF = 0x01, ST_SYS = 0x04, ST_CMD = 0x08, ST_UNLOCKED = 0x10, ST_AUX = 0x20 };

typedef struct i8042 {
    uam_device dev;            /* data port; owns the state */
    uam_device cmd_view;
    uam_signal kbd_irq, aux_irq, reset, a20;
    uint8_t    q[QUEUE], qsrc[QUEUE];
    unsigned   qhead, qlen;
    uint8_t    cfg, outport, last_was_cmd;
    uint8_t    ctrl_pending;   /* controller command waiting for its data byte */
    uint8_t    kbd_pending;    /* keyboard command waiting for its argument */
    uint8_t    aux_pending;
    bool       kbd_scan, aux_report, xlat_break;
    uint8_t    kbd_set, leds;
    /* uam_i8042_take_input: the input stream it takes key and pointer events from (NULL:
     * none, and nothing below runs), and the pointer's buttons held */
    uam_input *in;
    uint8_t    buttons;
} i8042;

static i8042 *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, i8042, dev); }
static i8042 *from_cmd(uam_device *d) { return UAM_CONTAINER_OF(d, i8042, cmd_view); }

/* The 8042's scan-code translation, set 2 -> set 1, for codes below 0x80. */
static const uint8_t xlat[128] = {
    0xff, 0x43, 0x41, 0x3f, 0x3d, 0x3b, 0x3c, 0x58, 0x64, 0x44, 0x42, 0x40, 0x3e, 0x0f, 0x29, 0x59,
    0x65, 0x38, 0x2a, 0x70, 0x1d, 0x10, 0x02, 0x5a, 0x66, 0x71, 0x2c, 0x1f, 0x1e, 0x11, 0x03, 0x5b,
    0x67, 0x2e, 0x2d, 0x20, 0x12, 0x05, 0x04, 0x5c, 0x68, 0x39, 0x2f, 0x21, 0x14, 0x13, 0x06, 0x5d,
    0x69, 0x31, 0x30, 0x23, 0x22, 0x15, 0x07, 0x5e, 0x6a, 0x72, 0x32, 0x24, 0x16, 0x08, 0x09, 0x5f,
    0x6b, 0x33, 0x25, 0x17, 0x18, 0x0b, 0x0a, 0x60, 0x6c, 0x34, 0x35, 0x26, 0x27, 0x19, 0x0c, 0x61,
    0x6d, 0x73, 0x28, 0x74, 0x1a, 0x0d, 0x62, 0x6e, 0x3a, 0x36, 0x1c, 0x1b, 0x75, 0x2b, 0x63, 0x76,
    0x55, 0x56, 0x77, 0x78, 0x79, 0x7a, 0x0e, 0x7b, 0x7c, 0x4f, 0x7d, 0x4b, 0x47, 0x7e, 0x7f, 0x6f,
    0x52, 0x53, 0x50, 0x4c, 0x4d, 0x48, 0x01, 0x45, 0x57, 0x4e, 0x51, 0x4a, 0x37, 0x49, 0x46, 0x54,
};

static void update_irqs(i8042 *k)
{
    uint8_t src = k->qlen ? k->qsrc[k->qhead] : SRC_CTRL;
    uam_signal_set(&k->kbd_irq, k->qlen && src != SRC_AUX && (k->cfg & CFG_KBD_INT));
    uam_signal_set(&k->aux_irq, k->qlen && src == SRC_AUX && (k->cfg & CFG_AUX_INT));
}

static void push_raw(i8042 *k, uint8_t b, uint8_t src)
{
    if (k->qlen == QUEUE)
        return;   /* overrun: the byte is lost */
    unsigned t = (k->qhead + k->qlen) % QUEUE;
    k->q[t] = b;
    k->qsrc[t] = src;
    k->qlen++;
    update_irqs(k);
}

/* A byte from the keyboard, translated to set 1 when enabled. */
static void push_kbd(i8042 *k, uint8_t b)
{
    if (!(k->cfg & CFG_XLAT)) {
        push_raw(k, b, SRC_KBD);
        return;
    }
    if (b == 0xF0) {             /* set-2 break prefix: folded into the next code */
        k->xlat_break = true;
        return;
    }
    uint8_t t = b < 0x80 ? xlat[b] : b == 0x83 ? 0x41 : b == 0x84 ? 0x54 : b;
    if (k->xlat_break && b != 0xE0 && b != 0xE1)
        t |= 0x80;
    if (b != 0xE0 && b != 0xE1)
        k->xlat_break = false;
    push_raw(k, t, SRC_KBD);
}

static uint8_t pop(i8042 *k)
{
    if (!k->qlen)
        return k->qhead ? k->q[(k->qhead + QUEUE - 1) % QUEUE] : 0;   /* the last byte again */
    uint8_t b = k->q[k->qhead];
    k->qhead = (k->qhead + 1) % QUEUE;
    k->qlen--;
    update_irqs(k);
    return b;
}

static void pulse_reset(i8042 *k)
{
    uam_signal_set(&k->reset, 1);
    uam_signal_set(&k->reset, 0);
}

/* ---- keyboard and mouse -------------------------------------------------- */

static void kbd_command(i8042 *k, uint8_t b)
{
    uint8_t pend = k->kbd_pending;
    k->kbd_pending = 0;
    switch (pend) {
    case 0xED: k->leds = b & 7; push_kbd(k, 0xFA); return;
    case 0xF3: push_kbd(k, 0xFA); return;
    case 0xF0:
        push_kbd(k, 0xFA);
        if (b == 0)
            push_kbd(k, k->kbd_set);
        else if (b <= 3)
            k->kbd_set = b;
        return;
    default: break;
    }
    switch (b) {
    case 0xED: case 0xF0: case 0xF3: k->kbd_pending = b; push_kbd(k, 0xFA); break;
    case 0xEE: push_kbd(k, 0xEE); break;
    case 0xF2: push_kbd(k, 0xFA); push_kbd(k, 0xAB); push_kbd(k, 0x83); break;
    case 0xF4: k->kbd_scan = true; push_kbd(k, 0xFA); break;
    case 0xF5: k->kbd_scan = false; push_kbd(k, 0xFA); break;
    case 0xF6: k->kbd_set = 2; push_kbd(k, 0xFA); break;
    case 0xFF: k->kbd_scan = true; k->kbd_set = 2; k->leds = 0; push_kbd(k, 0xFA); push_kbd(k, 0xAA); break;
    default:   push_kbd(k, 0xFA); break;   /* typematic/make-break modes and the like */
    }
}

static void aux_command(i8042 *k, uint8_t b)
{
    if (k->aux_pending) {         /* the argument of a sample-rate/resolution command */
        k->aux_pending = 0;
        push_raw(k, 0xFA, SRC_AUX);
        return;
    }
    switch (b) {
    case 0xF3: case 0xE8: k->aux_pending = b; push_raw(k, 0xFA, SRC_AUX); break;
    case 0xF2: push_raw(k, 0xFA, SRC_AUX); push_raw(k, 0x00, SRC_AUX); break;
    case 0xF4: k->aux_report = true; push_raw(k, 0xFA, SRC_AUX); break;
    case 0xF5: k->aux_report = false; push_raw(k, 0xFA, SRC_AUX); break;
    case 0xE9:                    /* status request: 3 status bytes */
        push_raw(k, 0xFA, SRC_AUX);
        push_raw(k, k->aux_report ? 0x20 : 0x00, SRC_AUX);
        push_raw(k, 0x02, SRC_AUX);
        push_raw(k, 0x64, SRC_AUX);
        break;
    case 0xFF:
        k->aux_report = false;
        push_raw(k, 0xFA, SRC_AUX);
        push_raw(k, 0xAA, SRC_AUX);
        push_raw(k, 0x00, SRC_AUX);
        break;
    default: push_raw(k, 0xFA, SRC_AUX); break;
    }
}

/* ---- controller ---------------------------------------------------------- */

static void ctrl_command(i8042 *k, uint8_t c)
{
    switch (c) {
    case 0x20: push_raw(k, k->cfg, SRC_CTRL); break;
    case 0x60: case 0xD1: case 0xD2: case 0xD3: case 0xD4: k->ctrl_pending = c; break;
    case 0xA7: k->cfg |= CFG_AUX_OFF; break;
    case 0xA8: k->cfg &= (uint8_t)~CFG_AUX_OFF; break;
    case 0xA9: push_raw(k, 0x00, SRC_CTRL); break;   /* mouse interface OK */
    case 0xAA: k->cfg |= CFG_SYS; push_raw(k, 0x55, SRC_CTRL); break;   /* self test passed */
    case 0xAB: push_raw(k, 0x00, SRC_CTRL); break;   /* keyboard interface OK */
    case 0xAD: k->cfg |= CFG_KBD_OFF; break;
    case 0xAE: k->cfg &= (uint8_t)~CFG_KBD_OFF; break;
    case 0xC0: push_raw(k, 0xBF, SRC_CTRL); break;   /* input port: not locked */
    case 0xD0: push_raw(k, k->outport, SRC_CTRL); break;
    case 0xDD: k->outport &= (uint8_t)~0x02; uam_signal_set(&k->a20, 0); break;   /* A20 off */
    case 0xDF: k->outport |= 0x02; uam_signal_set(&k->a20, 1); break;             /* A20 on */
    default:
        if (c >= 0xF0 && !(c & 1))   /* pulse output lines; bit 0 low = reset */
            pulse_reset(k);
        break;
    }
    update_irqs(k);
}

static void data_write(i8042 *k, uint8_t b)
{
    uint8_t pend = k->ctrl_pending;
    k->ctrl_pending = 0;
    switch (pend) {
    case 0x60: k->cfg = b; update_irqs(k); return;
    case 0xD1:
        k->outport = b | 0x01;
        uam_signal_set(&k->a20, (b >> 1) & 1);   /* output port bit 1: A20 gate */
        if (!(b & 1))
            pulse_reset(k);
        return;
    case 0xD2: push_kbd(k, b); return;
    case 0xD3: push_raw(k, b, SRC_AUX); return;
    case 0xD4: aux_command(k, b); return;
    default: kbd_command(k, b); return;
    }
}

static uam_status data_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    i8042 *k = from_dev(d);
    *val = pop(k);
    if (k->in)
        uam_input_accept_input(k->in);   /* room for more events */
    return UAM_OK;
}

static uam_status data_wr(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off; (void)size;
    i8042 *k = from_dev(d);
    k->last_was_cmd = 0;
    data_write(k, (uint8_t)v);
    return UAM_OK;
}

static uam_status cmd_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    i8042 *k = from_cmd(d);
    uint8_t st = ST_UNLOCKED | (k->cfg & CFG_SYS ? ST_SYS : 0) | (k->last_was_cmd ? ST_CMD : 0);
    if (k->qlen) {
        st |= ST_OBF;
        if (k->qsrc[k->qhead] == SRC_AUX)
            st |= ST_AUX;
    }
    *val = st;
    return UAM_OK;
}

static uam_status cmd_wr(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off; (void)size;
    i8042 *k = from_cmd(d);
    k->last_was_cmd = 1;
    ctrl_command(k, (uint8_t)v);
    return UAM_OK;
}

void uam_i8042_key(uam_device *d, const uint8_t *codes, size_t n)
{
    i8042 *k = from_dev(d);
    if (!k->kbd_scan || (k->cfg & CFG_KBD_OFF))
        return;
    for (size_t i = 0; i < n; i++)
        push_kbd(k, codes[i]);
}

/* ---- typing ASCII -------------------------------------------------------- */

static const char plain[] = "`1234567890-=qwertyuiop[]\\asdfghjkl;'zxcvbnm,./ \n\b\t";
static const char shifted[] = "~!@#$%^&*()_+QWERTYUIOP{}|ASDFGHJKL:\"ZXCVBNM<>?";
static const uint8_t code2[] = {
    0x0E, 0x16, 0x1E, 0x26, 0x25, 0x2E, 0x36, 0x3D, 0x3E, 0x46, 0x45, 0x4E, 0x55,
    0x15, 0x1D, 0x24, 0x2D, 0x2C, 0x35, 0x3C, 0x43, 0x44, 0x4D, 0x54, 0x5B, 0x5D,
    0x1C, 0x1B, 0x23, 0x2B, 0x34, 0x33, 0x3B, 0x42, 0x4B, 0x4C, 0x52,
    0x1A, 0x22, 0x21, 0x2A, 0x32, 0x31, 0x3A, 0x41, 0x49, 0x4A,
    0x29, 0x5A, 0x66, 0x0D,
};

size_t uam_i8042_type(uam_device *d, const char *text, size_t n)
{
    size_t done = 0;
    for (; done < n; done++) {
        const char *p = strchr(plain, text[done]);
        bool shift = false;
        if (!p || !text[done]) {
            p = strchr(shifted, text[done]);
            if (!p || !text[done])
                break;
            shift = true;
            p = plain + (p - shifted);
        }
        uint8_t c = code2[p - plain];
        uint8_t seq[8];
        size_t len = 0;
        if (shift) seq[len++] = 0x12;
        seq[len++] = c;
        seq[len++] = 0xF0;
        seq[len++] = c;
        if (shift) { seq[len++] = 0xF0; seq[len++] = 0x12; }
        uam_i8042_key(d, seq, len);
    }
    return done;
}

/* ---- an input stream (uam_i8042_take_input) ------------------------------ */

/* Each ember key's set-2 make code: one byte, or 0xE0 and one (the extended keys); print
 * screen and pause are sequences of their own (key_codes). */
static const uint8_t set2[UAM_KEY_COUNT] = {
    [UAM_KEY_A] = 0x1C, [UAM_KEY_B] = 0x32, [UAM_KEY_C] = 0x21, [UAM_KEY_D] = 0x23,
    [UAM_KEY_E] = 0x24, [UAM_KEY_F] = 0x2B, [UAM_KEY_G] = 0x34, [UAM_KEY_H] = 0x33,
    [UAM_KEY_I] = 0x43, [UAM_KEY_J] = 0x3B, [UAM_KEY_K] = 0x42, [UAM_KEY_L] = 0x4B,
    [UAM_KEY_M] = 0x3A, [UAM_KEY_N] = 0x31, [UAM_KEY_O] = 0x44, [UAM_KEY_P] = 0x4D,
    [UAM_KEY_Q] = 0x15, [UAM_KEY_R] = 0x2D, [UAM_KEY_S] = 0x1B, [UAM_KEY_T] = 0x2C,
    [UAM_KEY_U] = 0x3C, [UAM_KEY_V] = 0x2A, [UAM_KEY_W] = 0x1D, [UAM_KEY_X] = 0x22,
    [UAM_KEY_Y] = 0x35, [UAM_KEY_Z] = 0x1A,
    [UAM_KEY_0] = 0x45, [UAM_KEY_1] = 0x16, [UAM_KEY_2] = 0x1E, [UAM_KEY_3] = 0x26,
    [UAM_KEY_4] = 0x25, [UAM_KEY_5] = 0x2E, [UAM_KEY_6] = 0x36, [UAM_KEY_7] = 0x3D,
    [UAM_KEY_8] = 0x3E, [UAM_KEY_9] = 0x46,
    [UAM_KEY_SPACE] = 0x29, [UAM_KEY_ENTER] = 0x5A, [UAM_KEY_TAB] = 0x0D,
    [UAM_KEY_BACKSPACE] = 0x66, [UAM_KEY_ESCAPE] = 0x76, [UAM_KEY_APOSTROPHE] = 0x52,
    [UAM_KEY_COMMA] = 0x41, [UAM_KEY_MINUS] = 0x4E, [UAM_KEY_PERIOD] = 0x49,
    [UAM_KEY_SLASH] = 0x4A, [UAM_KEY_SEMICOLON] = 0x4C, [UAM_KEY_EQUAL] = 0x55,
    [UAM_KEY_LEFT_BRACKET] = 0x54, [UAM_KEY_BACKSLASH] = 0x5D, [UAM_KEY_RIGHT_BRACKET] = 0x5B,
    [UAM_KEY_GRAVE] = 0x0E, [UAM_KEY_EXTRA_BACKSLASH] = 0x61,
    [UAM_KEY_LEFT_SHIFT] = 0x12, [UAM_KEY_RIGHT_SHIFT] = 0x59, [UAM_KEY_LEFT_CTRL] = 0x14,
    [UAM_KEY_LEFT_ALT] = 0x11, [UAM_KEY_CAPS_LOCK] = 0x58, [UAM_KEY_NUM_LOCK] = 0x77,
    [UAM_KEY_SCROLL_LOCK] = 0x7E,
    [UAM_KEY_F1] = 0x05, [UAM_KEY_F2] = 0x06, [UAM_KEY_F3] = 0x04, [UAM_KEY_F4] = 0x0C,
    [UAM_KEY_F5] = 0x03, [UAM_KEY_F6] = 0x0B, [UAM_KEY_F7] = 0x83, [UAM_KEY_F8] = 0x0A,
    [UAM_KEY_F9] = 0x01, [UAM_KEY_F10] = 0x09, [UAM_KEY_F11] = 0x78, [UAM_KEY_F12] = 0x07,
    [UAM_KEY_KP_0] = 0x70, [UAM_KEY_KP_1] = 0x69, [UAM_KEY_KP_2] = 0x72, [UAM_KEY_KP_3] = 0x7A,
    [UAM_KEY_KP_4] = 0x6B, [UAM_KEY_KP_5] = 0x73, [UAM_KEY_KP_6] = 0x74, [UAM_KEY_KP_7] = 0x6C,
    [UAM_KEY_KP_8] = 0x75, [UAM_KEY_KP_9] = 0x7D, [UAM_KEY_KP_PERIOD] = 0x71,
    [UAM_KEY_KP_PLUS] = 0x79, [UAM_KEY_KP_MINUS] = 0x7B, [UAM_KEY_KP_MULTIPLY] = 0x7C,
    /* extended (0xE0 first) */
    [UAM_KEY_RIGHT_CTRL] = 0x14, [UAM_KEY_RIGHT_ALT] = 0x11, [UAM_KEY_LEFT_META] = 0x1F,
    [UAM_KEY_RIGHT_META] = 0x27, [UAM_KEY_MENU] = 0x2F, [UAM_KEY_UP] = 0x75,
    [UAM_KEY_DOWN] = 0x72, [UAM_KEY_LEFT] = 0x6B, [UAM_KEY_RIGHT] = 0x74,
    [UAM_KEY_INSERT] = 0x70, [UAM_KEY_DELETE] = 0x71, [UAM_KEY_HOME] = 0x6C,
    [UAM_KEY_END] = 0x69, [UAM_KEY_PAGE_UP] = 0x7D, [UAM_KEY_PAGE_DOWN] = 0x7A,
    [UAM_KEY_KP_DIVIDE] = 0x4A, [UAM_KEY_KP_ENTER] = 0x5A,
};

static bool extended(unsigned key)
{
    switch (key) {
    case UAM_KEY_RIGHT_CTRL: case UAM_KEY_RIGHT_ALT: case UAM_KEY_LEFT_META:
    case UAM_KEY_RIGHT_META: case UAM_KEY_MENU: case UAM_KEY_UP: case UAM_KEY_DOWN:
    case UAM_KEY_LEFT: case UAM_KEY_RIGHT: case UAM_KEY_INSERT: case UAM_KEY_DELETE:
    case UAM_KEY_HOME: case UAM_KEY_END: case UAM_KEY_PAGE_UP: case UAM_KEY_PAGE_DOWN:
    case UAM_KEY_KP_DIVIDE: case UAM_KEY_KP_ENTER:
        return true;
    }
    return false;
}

#define KEY_MAX 8u   /* the longest sequence a key event makes (pause) */

/* The set-2 bytes a key's press (down) or release makes, at most KEY_MAX; 0: none (no
 * such key, or pause's release, which sends nothing). */
static size_t key_codes(unsigned key, bool down, uint8_t *out)
{
    static const uint8_t prt_make[] = { 0xE0, 0x12, 0xE0, 0x7C };
    static const uint8_t prt_break[] = { 0xE0, 0xF0, 0x7C, 0xE0, 0xF0, 0x12 };
    static const uint8_t pause[] = { 0xE1, 0x14, 0x77, 0xE1, 0xF0, 0x14, 0xF0, 0x77 };
    size_t n = 0;
    if (key == UAM_KEY_PRINT_SCREEN) {
        const uint8_t *p = down ? prt_make : prt_break;
        n = down ? sizeof(prt_make) : sizeof(prt_break);
        memcpy(out, p, n);
        return n;
    }
    if (key == UAM_KEY_PAUSE) {
        if (down)
            memcpy(out, pause, n = sizeof(pause));
        return n;
    }
    if (key >= UAM_KEY_COUNT || !set2[key])
        return 0;
    if (extended(key))
        out[n++] = 0xE0;
    if (!down)
        out[n++] = 0xF0;
    out[n++] = set2[key];
    return n;
}

/* A movement report of the mouse: buttons, X and Y (up positive), each clamped with its
 * overflow bit. */
static void aux_packet(i8042 *k, int32_t dx, int32_t dy)
{
    uint8_t b0 = 0x08 | (k->buttons & 7);
    if (dx < -256 || dx > 255) {
        b0 |= 0x40;
        dx = dx < 0 ? -256 : 255;
    }
    if (dy < -256 || dy > 255) {
        b0 |= 0x80;
        dy = dy < 0 ? -256 : 255;
    }
    b0 |= (dx < 0 ? 0x10 : 0) | (dy < 0 ? 0x20 : 0);
    push_raw(k, b0, SRC_AUX);
    push_raw(k, (uint8_t)dx, SRC_AUX);
    push_raw(k, (uint8_t)dy, SRC_AUX);
}

/* Events the controller takes now: as many as its queue holds the longest bytes of. */
static size_t in_can_receive(void *ctx)
{
    const i8042 *k = ctx;
    return (QUEUE - k->qlen) / KEY_MAX;
}

/* Device 0's events: a key's scan codes through the keyboard (dropped, as a keyboard drops
 * them, while it does not scan or its interface is off), a button or a movement as a report
 * of the mouse while it reports (its interface on); a wheel, an axis and another device's
 * events are passed over. */
static void in_receive(void *ctx, const uam_input_event *ev, size_t n)
{
    i8042 *k = ctx;
    for (size_t i = 0; i < n; i++) {
        if (ev[i].device)
            continue;
        const bool aux = k->aux_report && !(k->cfg & CFG_AUX_OFF);
        switch (ev[i].kind) {
        case UAM_INPUT_KEY: {
            uint8_t codes[KEY_MAX];
            const size_t len = key_codes(ev[i].code, ev[i].value != 0, codes);
            if (k->kbd_scan && !(k->cfg & CFG_KBD_OFF))
                for (size_t j = 0; j < len; j++)
                    push_kbd(k, codes[j]);
            break;
        }
        case UAM_INPUT_BUTTON:
            if (ev[i].code > 2)
                break;
            /* PS/2: bit 0 left (the primary), bit 1 right, bit 2 middle */
            if (ev[i].value)
                k->buttons |= (uint8_t)(1u << ev[i].code);
            else
                k->buttons &= (uint8_t)~(1u << ev[i].code);
            if (aux)
                aux_packet(k, 0, 0);
            break;
        case UAM_INPUT_MOTION:
            if (aux && ev[i].code == UAM_MOTION_X)
                aux_packet(k, ev[i].value, 0);
            else if (aux && ev[i].code == UAM_MOTION_Y)
                aux_packet(k, 0, ev[i].value <= INT32_MIN + 1 ? INT32_MAX : -ev[i].value);
            break;
        default:
            break;
        }
    }
}

uam_status uam_i8042_take_input(uam_device *d, uam_input *in)
{
    if (!d || !in)
        return UAM_ERR_INVALID;
    from_dev(d)->in = in;
    return UAM_OK;
}

static void i8042_seal(uam_brick *brick)
{
    i8042 *k = from_dev(uam_device_of(brick));
    if (k->in)
        uam_input_set_frontend(k->in, in_can_receive, in_receive, k);
}

static void i8042_destroy(uam_brick *brick)
{
    i8042 *k = from_dev(uam_device_of(brick));
    if (k->in)
        uam_input_set_frontend(k->in, NULL, NULL, NULL);
}

/* ---- device -------------------------------------------------------------- */

static void i8042_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    i8042 *k = from_dev(d);
    k->qhead = k->qlen = 0;
    k->cfg = CFG_KBD_INT | CFG_SYS | CFG_AUX_OFF | CFG_XLAT;
    k->outport = 0x03;
    uam_signal_set(&k->a20, 1);
    k->last_was_cmd = 0;
    k->ctrl_pending = k->kbd_pending = k->aux_pending = 0;
    k->kbd_scan = true;
    k->aux_report = false;
    k->xlat_break = false;
    k->kbd_set = 2;
    k->leds = 0;
    update_irqs(k);
    uam_signal_set(&k->reset, 0);
}

static void i8042_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    i8042 *k = from_dev(d);
    uam_state_put_bytes(w, k->q, sizeof(k->q));
    uam_state_put_bytes(w, k->qsrc, sizeof(k->qsrc));
    uam_state_put_u32(w, k->qhead);
    uam_state_put_u32(w, k->qlen);
    const uint8_t b[] = { k->cfg, k->outport, k->last_was_cmd, k->ctrl_pending, k->kbd_pending,
                          k->aux_pending, k->kbd_scan, k->aux_report, k->xlat_break, k->kbd_set,
                          k->leds };
    uam_state_put_bytes(w, b, sizeof(b));
    uam_state_put_signal(w, &k->kbd_irq);
    uam_state_put_signal(w, &k->aux_irq);
    uam_state_put_signal(w, &k->reset);
    if (k->in)
        uam_state_put_u8(w, k->buttons);   /* taking an input stream only */
}

static void i8042_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    i8042 *k = from_dev(d);
    uam_state_get_bytes(r, k->q, sizeof(k->q));
    uam_state_get_bytes(r, k->qsrc, sizeof(k->qsrc));
    k->qhead = uam_state_get_u32(r) % QUEUE;
    k->qlen = uam_state_get_u32(r);
    if (k->qlen > QUEUE) k->qlen = QUEUE;
    uint8_t b[11];
    uam_state_get_bytes(r, b, sizeof(b));
    k->cfg = b[0]; k->outport = b[1]; k->last_was_cmd = b[2]; k->ctrl_pending = b[3];
    k->kbd_pending = b[4]; k->aux_pending = b[5]; k->kbd_scan = b[6]; k->aux_report = b[7];
    k->xlat_break = b[8]; k->kbd_set = b[9]; k->leds = b[10];
    k->a20.level = (k->outport >> 1) & 1;   /* its receiver keeps its own input level */
    uam_state_get_signal(r, &k->kbd_irq);
    uam_state_get_signal(r, &k->aux_irq);
    uam_state_get_signal(r, &k->reset);
    if (k->in) {
        k->buttons = uam_state_get_u8(r) & 7;
        uam_input_accept_input(k->in);   /* the queue's room changed */
    }
}

/* ---- names for tools (the 8042 keyboard controller as PC references name it) ---- */

static const uam_reg data_names[] = {
    { .name = "DATA", .off = 0, .width = 1 },
};
static const uam_reg_table data_table = {
    .name = "8042-data", .regs = data_names, .nregs = UAM_ARRAY_LEN(data_names),
    .flags = UAM_REGS_DESCRIBE,
};

static const uam_field status_fields[] = {
    { "OBF", 0, 1 }, { "IBF", 1, 1 }, { "SYS", 2, 1 }, { "A2", 3, 1 }, { "INH_N", 4, 1 },
    { "AUX_OBF", 5, 1 }, { "TIMEOUT", 6, 1 }, { "PARITY", 7, 1 },
};
static const uam_reg cmd_names[] = {
    { .name = "STATUS", .off = 0, .width = 1, .flags = UAM_REG_RD, .fields = status_fields,
      .nfields = UAM_ARRAY_LEN(status_fields) },
    { .name = "COMMAND", .off = 0, .width = 1, .flags = UAM_REG_WR },
};
static const uam_reg_table cmd_table = {
    .name = "8042-command", .regs = cmd_names, .nregs = UAM_ARRAY_LEN(cmd_names),
    .flags = UAM_REGS_DESCRIBE,
};

static bool data_regs(const uam_device *d, uam_reg_view *v)
{
    (void)d;
    v->table = &data_table;
    return true;
}

static bool cmd_regs(const uam_device *d, uam_reg_view *v)
{
    (void)d;
    v->table = &cmd_table;
    return true;
}

static const uam_device_ops data_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,8042-kbc", .reset = i8042_reset,
               .save = i8042_save, .restore = i8042_restore, .seal = i8042_seal,
               .destroy = i8042_destroy },
    .impl_min = 1, .impl_max = 1, .read = data_read, .write = data_wr, .regs = data_regs,
};
static const uam_device_ops cmd_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,8042-kbc-cmd", .flags = UAM_BRICK_STATELESS },
    .impl_min = 1, .impl_max = 1, .read = cmd_read, .write = cmd_wr, .regs = cmd_regs,
};

uam_device *uam_i8042_create(uam_machine *m, const char *name)
{
    i8042 *k = uam_device_new(m, name, sizeof(*k), &data_ops);
    if (!k)
        return NULL;
    uam_device_init(&k->cmd_view, &cmd_ops, uam_brick_name(&k->dev.brick));
    uam_signal_init(&k->kbd_irq);
    uam_signal_init(&k->aux_irq);
    uam_signal_init(&k->reset);
    uam_signal_init(&k->a20);
    uam_line_out(&k->dev.brick, "kbd", &k->kbd_irq);
    uam_line_out(&k->dev.brick, "aux", &k->aux_irq);
    uam_line_out(&k->dev.brick, "reset", &k->reset);
    uam_line_out(&k->dev.brick, "a20", &k->a20);
    return &k->dev;
}

uam_device *uam_i8042_data(uam_device *d) { return d; }
uam_device *uam_i8042_cmd(uam_device *d)  { return &from_dev(d)->cmd_view; }
