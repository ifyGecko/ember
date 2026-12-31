/*
 * uam/input.h - Input streams: typed events (keys, pointer buttons, pointer motion, axes)
 * entering a machine from the host or from a script (REDESIGN 23.9).
 *
 * An input stream is a backend (backend.h) of the class UAM_BACKEND_INPUT: a brick of the
 * world, opened under a name, in no machine's list and in no snapshot's brick list, found as
 * "/NAME", freed by the world after its machines. A device (an input controller: a keyboard
 * controller, a game port) takes it in its seal op by setting its frontend, as a UART takes
 * a chardev:
 *
 *     uam_input_set_frontend(in, can_receive, receive, dev);
 *     ...when the guest frees room:  uam_input_accept_input(in);
 *
 * Events. An event is {device, kind, code, value}:
 *   device  which input device of the board it is for (0 to 255): a board with one
 *           keyboard and one pointer gives both 0; a frontend passes over events of other
 *           devices
 *   kind    UAM_INPUT_KEY     code: a key (uam_key, below); value 1 pressed, 0 released
 *           UAM_INPUT_BUTTON  code: a pointer button (0 the primary, 1 the secondary, 2 the
 *                             middle, then any); value 1 pressed, 0 released
 *           UAM_INPUT_MOTION  code: UAM_MOTION_X (right positive), UAM_MOTION_Y (down
 *                             positive), UAM_MOTION_WHEEL (away from the user positive);
 *                             value: the relative motion
 *           UAM_INPUT_AXIS    code: an absolute axis of the device (0, 1, ...); value: its
 *                             position
 * The kinds are few on purpose: what a key or an axis means to a guest is the frontend's
 * (a device's or a board's key map), not the stream's.
 *
 * Keys. ember's own key codes (uam_key): the keys of a full keyboard by what they are, not
 * by any device's code. Letters 1 to 26, digits 27 to 36, then the rest as the enum lists
 * them; 0 is no key. uam_key_name gives each its name, the name the scripted input file
 * takes ("a", "0", "enter", "left-shift", "f1", "kp-7", ...), uam_key_from_name the code
 * of a name. Which device code a key becomes is the frontend's: an i8042 turns a key into
 * its scan codes (dev/i8042.h), a board's matrix into a row and a column.
 *
 * Entries. An entry is a list of events, entered with uam_stream_input (backend.h) as bytes
 * in a fixed encoding, the same on every host, so that the recorder and the replayer
 * (record.h) take an input stream's entries as they take a chardev's bytes: each event
 * UAM_INPUT_EVENT_SIZE bytes, device (u8), kind (u8), code (u16, little-endian), value
 * (s32, little-endian, two's complement); uam_input_encode and uam_input_decode convert.
 * uam_input_push encodes and enters at the taking machine's time now. An entry enters whole
 * events only: the stream takes as many events as its queue has room for, in order, and
 * returns their bytes (an event of no kind, or the bytes of part of one, ends what it
 * takes). The observers (uam_stream_add_observer) are told the bytes of the events queued.
 *
 * From a tool. A tool or a program enters events with uam_input_enter: ONE ENTRY, which comes in
 * a tick after the time the taking machine's clock shows, after everything else of that tick
 * (UAM_TIMER_ORDER_INPUT, clock.h), as a change of a slot from outside does (slot.h), with a
 * recorder or without one. So a program that acts while the machine stands still makes the
 * same run every time, and a recording of a session holds what was entered as the stream's
 * entries. Entries asked for in one tick come in together, in the order asked; what the queue
 * has no room for comes in as the frontend takes some, a tick after it did. What has not come in
 * is in no snapshot, and a restore drops it. A machine asleep in a world of several is woken for
 * it, and it comes in the tick after the time it is woken at. Any input stream takes a tool's
 * entries; one opened with uam_input_tool_open has no other source. That stream is not live:
 * placed and unused it changes nothing. A tool that acts on a RUNNING machine acts at a moment
 * the host chose, which only a log repeats: stop, then act.
 * The fuzz harness feeds such a stream too (fuzz.h, the route events:/STREAM), with events that
 * enter in the guest's own run and not a tick after it.
 *
 * Queued events. Events the frontend cannot take yet wait in the stream's queue
 * (UAM_INPUT_QUEUE events) and are handed over when it calls uam_input_accept_input; a
 * frontend's can_receive says how many it takes now. Like a chardev's ring, the queue is the
 * taking machine's state, saved as the record "backend/NAME" only when there is something
 * in it or a source mid-way (backend.h, "Queued input"); a held stream (uam_input_hold)
 * hands nothing over and saves nothing that is not yet the machine's.
 *
 * Sources. ember ships two: a stream nothing but a tool feeds (uam_input_tool_open, "From a
 * tool", above), and the SCRIPTED INPUT FILE (uam_input_script_open, below): deterministic,
 * named in a recorder's log by its spec and digest instead of recorded, and taken wherever a
 * console's script: is (fuzzing, the threaded runner, snapshots). A live
 * source is a host window's or a game controller's, and lives outside the library (REDESIGN
 * 23.16, decision 10): a program writes it as a backend type of its own (uam_input_new with
 * its ops, flagged UAM_BRICK_NONDETERMINISTIC or with a `live` op), whose poll reads the
 * host and passes events with uam_input_push, and places it on the host loop
 * (uam_host_add_input, host.h), which polls it between blocks as it polls a console. Its
 * input is then recordable as a chardev's is: under a recorder what the poll passes enters
 * one tick later from the recorder's timer, and the log replays it (record.h).
 *
 * Holding. The owner holds a stream (uam_input_hold) while the machine is set up, as a
 * chardev: nothing is handed to the frontend, and a scripted source does not begin, until
 * it is released (the board's power-on reset or a snapshot restore would otherwise lose
 * events entered at once). uam-run holds /input until the run starts.
 *
 * Threads: the world's thread, as every backend (backend.h).
 *
 * Dependencies: backend.h, chardev.h, common.h.
 */
#ifndef UAM_INPUT_H
#define UAM_INPUT_H

#include "uam/backend.h"
#include "uam/chardev.h"
#include "uam/common.h"

#define UAM_INPUT_QUEUE      256u   /* events a stream keeps for its frontend */
#define UAM_INPUT_EVENT_SIZE 8u     /* bytes of an encoded event */

typedef enum uam_input_kind {
    UAM_INPUT_KEY    = 1,   /* code a uam_key; value 1 pressed, 0 released */
    UAM_INPUT_BUTTON = 2,   /* code a pointer button; value 1 pressed, 0 released */
    UAM_INPUT_MOTION = 3,   /* code UAM_MOTION_*; value the relative motion */
    UAM_INPUT_AXIS   = 4,   /* code an absolute axis; value its position */
} uam_input_kind;

enum { UAM_MOTION_X = 0, UAM_MOTION_Y = 1, UAM_MOTION_WHEEL = 2 };

typedef struct uam_input_event {
    uint8_t  device;
    uint8_t  kind;    /* uam_input_kind */
    uint16_t code;
    int32_t  value;
} uam_input_event;

/* ember's key codes (above, "Keys"). The comment is the key's name (uam_key_name). */
typedef enum uam_key {
    UAM_KEY_NONE = 0,
    UAM_KEY_A = 1, UAM_KEY_B, UAM_KEY_C, UAM_KEY_D, UAM_KEY_E, UAM_KEY_F, UAM_KEY_G,
    UAM_KEY_H, UAM_KEY_I, UAM_KEY_J, UAM_KEY_K, UAM_KEY_L, UAM_KEY_M, UAM_KEY_N, UAM_KEY_O,
    UAM_KEY_P, UAM_KEY_Q, UAM_KEY_R, UAM_KEY_S, UAM_KEY_T, UAM_KEY_U, UAM_KEY_V, UAM_KEY_W,
    UAM_KEY_X, UAM_KEY_Y, UAM_KEY_Z,                              /* "a" .. "z": 1 to 26 */
    UAM_KEY_0 = 27, UAM_KEY_1, UAM_KEY_2, UAM_KEY_3, UAM_KEY_4, UAM_KEY_5, UAM_KEY_6,
    UAM_KEY_7, UAM_KEY_8, UAM_KEY_9,                              /* "0" .. "9": 27 to 36 */
    UAM_KEY_SPACE = 37,         /* "space" */
    UAM_KEY_ENTER,              /* "enter" */
    UAM_KEY_TAB,                /* "tab" */
    UAM_KEY_BACKSPACE,          /* "backspace" */
    UAM_KEY_ESCAPE,             /* "escape" */
    UAM_KEY_APOSTROPHE,         /* "apostrophe"     ' " */
    UAM_KEY_COMMA,              /* "comma"          , < */
    UAM_KEY_MINUS,              /* "minus"          - _ */
    UAM_KEY_PERIOD,             /* "period"         . > */
    UAM_KEY_SLASH,              /* "slash"          / ? */
    UAM_KEY_SEMICOLON,          /* "semicolon"      ; : */
    UAM_KEY_EQUAL,              /* "equal"          = + */
    UAM_KEY_LEFT_BRACKET,       /* "left-bracket"   [ { */
    UAM_KEY_BACKSLASH,          /* "backslash"      \ | */
    UAM_KEY_RIGHT_BRACKET,      /* "right-bracket"  ] } */
    UAM_KEY_GRAVE,              /* "grave"          ` ~ */
    UAM_KEY_EXTRA_BACKSLASH,    /* "extra-backslash": the key beside the left shift that some
                                 * layouts have */
    UAM_KEY_LEFT_SHIFT = 54,    /* "left-shift" */
    UAM_KEY_RIGHT_SHIFT,        /* "right-shift" */
    UAM_KEY_LEFT_CTRL,          /* "left-ctrl" */
    UAM_KEY_RIGHT_CTRL,         /* "right-ctrl" */
    UAM_KEY_LEFT_ALT,           /* "left-alt" */
    UAM_KEY_RIGHT_ALT,          /* "right-alt" */
    UAM_KEY_LEFT_META,          /* "left-meta" */
    UAM_KEY_RIGHT_META,         /* "right-meta" */
    UAM_KEY_CAPS_LOCK = 62,     /* "caps-lock" */
    UAM_KEY_NUM_LOCK,           /* "num-lock" */
    UAM_KEY_SCROLL_LOCK,        /* "scroll-lock" */
    UAM_KEY_F1 = 65, UAM_KEY_F2, UAM_KEY_F3, UAM_KEY_F4, UAM_KEY_F5, UAM_KEY_F6,
    UAM_KEY_F7, UAM_KEY_F8, UAM_KEY_F9, UAM_KEY_F10, UAM_KEY_F11, UAM_KEY_F12,
                                /* "f1" .. "f12": 65 to 76 */
    UAM_KEY_UP = 77,            /* "up" */
    UAM_KEY_DOWN,               /* "down" */
    UAM_KEY_LEFT,               /* "left" */
    UAM_KEY_RIGHT,              /* "right" */
    UAM_KEY_INSERT,             /* "insert" */
    UAM_KEY_DELETE,             /* "delete" */
    UAM_KEY_HOME,               /* "home" */
    UAM_KEY_END,                /* "end" */
    UAM_KEY_PAGE_UP,            /* "page-up" */
    UAM_KEY_PAGE_DOWN,          /* "page-down" */
    UAM_KEY_PRINT_SCREEN = 87,  /* "print-screen" */
    UAM_KEY_PAUSE,              /* "pause" */
    UAM_KEY_MENU,               /* "menu" */
    UAM_KEY_KP_0 = 90, UAM_KEY_KP_1, UAM_KEY_KP_2, UAM_KEY_KP_3, UAM_KEY_KP_4,
    UAM_KEY_KP_5, UAM_KEY_KP_6, UAM_KEY_KP_7, UAM_KEY_KP_8, UAM_KEY_KP_9,
                                /* "kp-0" .. "kp-9": 90 to 99, the numeric keypad's */
    UAM_KEY_KP_PERIOD = 100,    /* "kp-period" */
    UAM_KEY_KP_PLUS,            /* "kp-plus" */
    UAM_KEY_KP_MINUS,           /* "kp-minus" */
    UAM_KEY_KP_MULTIPLY,        /* "kp-multiply" */
    UAM_KEY_KP_DIVIDE,          /* "kp-divide" */
    UAM_KEY_KP_ENTER,           /* "kp-enter" */
    UAM_KEY_COUNT               /* 106: the codes are below it */
} uam_key;

/* A key's name; NULL for UAM_KEY_NONE and a code that is not a key. */
const char *uam_key_name(unsigned code);
/* The key of a name (as uam_key_name gives it); UAM_KEY_NONE when none is. */
uam_key     uam_key_from_name(const char *name);

/* ---- the encoding ---- */

/* n events into out (n * UAM_INPUT_EVENT_SIZE bytes); the bytes written. */
size_t uam_input_encode(const uam_input_event *ev, size_t n, uint8_t *out);
/* Events of `data` (len bytes) into out, at most max: how many, stopping before an event of
 * no kind (not 1 to 4) and before the bytes of part of one. */
size_t uam_input_decode(const void *data, size_t len, uam_input_event *out, size_t max);

/* ---- the stream ---- */

typedef struct uam_input      uam_input;
typedef struct uam_input_tool uam_input_tool;

typedef struct uam_input_ops {
    uam_backend_ops backend;   /* .brick.type = "input-script", .brick.destroy, .live, ... */
    /* Host file descriptor to wait on for input, or -1; optional. */
    int  (*fd)(uam_input *in);
    /* Read the source without blocking and pass its events with uam_input_push (or
     * uam_stream_input); optional. Called by the host loop (uam_input_poll), and, for a
     * source without a descriptor, when the frontend takes from the queue and when the
     * stream is taken or released (a script goes on). */
    void (*poll)(uam_input *in);
    /* A restore of the taking machine has ended (optional): `placed` says whether the
     * snapshot held the source's place (restore_place was applied). A source that keeps a
     * timer re-arms it here when the place was left as it was. */
    void (*restored)(uam_input *in, bool placed);
} uam_input_ops;

struct uam_input {
    uam_backend          backend;   /* first member: the brick (backend.h) */
    const uam_input_ops *ops;
    /* frontend */
    size_t (*can_receive)(void *ctx);
    void   (*receive)(void *ctx, const uam_input_event *ev, size_t n);
    void    *fe_ctx;
    /* events not yet taken by the frontend */
    uam_input_event q[UAM_INPUT_QUEUE];
    unsigned        q_head, q_len;
    bool            held;     /* uam_input_hold: queue, hand nothing over, begin nothing */
    bool            placed;   /* a restore applied the source's place (snapshot.c's) */
    /* what a tool entered and has not come in (input_tool.c's); NULL: no tool's stream */
    uam_input_tool *tool;
};

/* For a backend implementation: `size` bytes (at least sizeof(uam_input)), zeroed, beginning
 * with the stream, opened in w as `name` (backend.h). NULL, with the reason logged: the name
 * is not one or is taken (the line names the holder), out of memory. */
void *uam_input_new(uam_world *w, const char *name, size_t size, const uam_input_ops *ops);

/* The brick as an input stream, or NULL if it is not one (or is NULL). */
static inline uam_input *uam_brick_input(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_INPUT ? (uam_input *)(void *)be : NULL;
}

/* ---- frontend (device) side ---- */
/* In the device's seal op (the stream records the device as its taker); NULL receive lets
 * go. can_receive: how many events it takes now (NULL: any number). */
void   uam_input_set_frontend(uam_input *in, size_t (*can_receive)(void *ctx),
                              void (*receive)(void *ctx, const uam_input_event *ev, size_t n),
                              void *ctx);
/* The frontend has room again: hand over what waits (a source without a descriptor goes on
 * first). */
void   uam_input_accept_input(uam_input *in);

/* ---- backend (source) side ---- */
/* Enter n events now (uam_stream_input at uam_backend_now): the events taken (queued, kept
 * by a recorder, or dropped by a replayer, which takes the log's instead: n). */
size_t uam_input_push(uam_input *in, const uam_input_event *ev, size_t n);
/* Events the queue has room for now; 0 while a recorder keeps events of the stream not
 * entered yet (record.h): a source reads no more from the host then. */
size_t uam_input_room(const uam_input *in);

/* ---- owner side ---- */
void   uam_input_hold(uam_input *in, bool hold);
int    uam_input_fd(uam_input *in);
void   uam_input_poll(uam_input *in);

/* ---- a tool's side ---- */
/* A stream with no source of its own (type "input-tool"): what enters it is what a tool or a
 * program enters. A recorder watches it as a live one. NULL, with the reason logged: the name. */
uam_input *uam_input_tool_open(uam_world *w, const char *name);
/* n events (each of a kind) as one entry, a tick from now ("From a tool", above). *tick (may be
 * NULL): the tick at which it comes in; UINT64_MAX when that is not known yet: the machine sleeps
 * in a world, or what is before it fills the queue. Refused, nothing entered and the reason
 * logged: UAM_ERR_INVALID, no events, one of no kind, the world not sealed, a stream no device
 * took; UAM_ERR_ILLEGAL, a world on the threaded runner, a replay that follows its log
 * (uam_record_tool_input ends it first: a tool's part), a recorder that has stopped its input or
 * does not watch the stream, among them a scripted one, which the log names and does not record. */
uam_status uam_input_enter(uam_input *in, const uam_input_event *ev, size_t n, uint64_t *tick);
/* Whether uam_input_enter would refuse any entry now, and the line it would log, in why[n]. */
bool       uam_input_refuses(const uam_input *in, char *why, size_t n);
/* The events entered (under a recorder, whatever the source) that have not come in; *tick (may
 * be NULL; written when there are any): when the next of them do, UINT64_MAX as above. */
size_t     uam_input_asked(const uam_input *in, uint64_t *tick);
/* One event line of the script's grammar (below: "press enter", "axis 0 -120") as events, *n of
 * them in ev[max]. *device (NULL: 0) is the device they are for; a "device N" line sets it and
 * has no events. A line of another kind (the script's waits among them) or a wrong one, or more
 * events than max: UAM_ERR_INVALID, *n 0, *device as it was, what is wrong in why[nwhy]. */
uam_status uam_input_parse(const char *line, uint8_t *device, uam_input_event *ev, size_t max,
                           size_t *n, char *why, size_t nwhy);

/* ---- the scripted input file ---- */

/*
 * A script of input events (type "input-script"), deterministic, one step a line, written
 * as a console's script:FILE (uam/host.h) is: the keyword, a single space, its text; blank
 * lines and lines starting with # skipped; TEXT verbatim with the escapes \n \r \t \\ \xHH.
 *
 *   expect TEXT       wait until the watched console's output, from the moment the step is
 *                     reached, contains TEXT (an empty TEXT: at once)
 *   wait TIME         wait TIME from the moment the step is reached
 *   at TIME           wait until the taking machine's clock reads TIME (its time from
 *                     power-on); a time already past: at once
 *   frame N           wait until frame N begins (uam_machine_set_frames: the board declares
 *                     what a frame is; no presenter need show them); already begun: at once
 *   wait N frames     wait until the N-th frame to begin after the step is reached (N at
 *                     least 1)
 *   on WHERE[,hart=NAME][,space=NAME][,len=N][,if COND]...[,count=N]
 *                     wait until a tick after the place was reached the N-th time (1 unless
 *                     given) since the step was reached: a rule's WHERE, items and expressions
 *                     (rules.h) with no action
 *   poll TIME [hart=NAME] COND
 *                     wait until COND, a rule's expression, is not 0, looked at TIME after
 *                     the step is reached and every TIME after that
 *   down KEY...       the keys pressed, in turn (key names: uam_key_name)
 *   up KEY...         the keys released, in turn
 *   press KEY...      each key pressed and released, in turn
 *   type TEXT         each character's key pressed and released, with left-shift held around
 *                     it where a US keyboard layout types it shifted (A-Z and the shifted
 *                     symbols); \n is enter, \t tab, \x08 backspace, \x1b escape; any
 *                     other character no key of a US layout types is refused
 *   button N down     pointer button N (0 to 65535) pressed
 *   button N up       ... released
 *   click N...        each button pressed and released, in turn
 *   move DX DY        pointer motion (DX right, DY down; negative left, up)
 *   wheel D           wheel motion (away from the user positive)
 *   axis N VALUE      absolute axis N (0 to 65535) at VALUE
 *   device N          the event lines after it are device N's (0 to 255; 0 at the start)
 *
 * TIME is a whole number of the taking machine's clock's ticks, or a whole number followed
 * by a unit, ns, us, ms or s (with or without a space), converted with the clock's rate
 * (clock.h) and rounded up: "wait 500", "wait 10ms", "at 2 s". Numbers are decimal (DX, DY, D
 * and VALUE may have a sign).
 *
 * Event lines one after another (down, up, press, type, button, click, move, wheel, axis;
 * `device` between them too) are ONE ENTRY: their events entered at once, in order, at the
 * time the first is reached. An entry the queue has no room for waits, the rest of it
 * entered as the frontend takes some (as a console script's send waits for ring room); the
 * steps after it wait with it. A time step's wait runs from when the step is reached: from
 * the end of the step before it.
 *
 * Frames, places, conditions. wait.h has what `frame`, `on` and `poll` mean, which a program and
 * the monitor wait for with the same words. Names in their expressions are the machine's wait
 * symbols (uam_machine_set_wait_symbols). They are of the machine that takes the stream, so
 * they are read when it is known: by uam_input_script_check, else as the script begins, which it
 * does not where one does not fit (an error line). An `on` counts only while it is the current
 * step: of an instruction whose console output completes the expect before it, an access counts
 * and its own pc does not. The rules of all of them are in the machine from the script's
 * beginning until the last has passed, whichever step it is on. A virtual range is watched where
 * the hart mapped it when the script began, also in a run on from a snapshot. A poll costs the
 * guest nothing and the host one timer and one expression a look; its looks are rounds of
 * timers, so a guest that sleeps through uam_machine_set_max_stall of them is a livelock.
 *
 * Running. The script begins when its stream is taken (the device's seal op) and not held,
 * or when it is released (uam_input_hold): uam-run releases it when the run starts, after
 * the power-on reset and any --load-snapshot, so `wait` counts from there and `at` is the
 * machine's time. An entry enters at the time it is reached: inside the timer that ends a
 * wait (a timer of the taking machine's clock, not a host's: the script is the machine's,
 * an ordinary timer: its place among the timers of its tick is the moment it was armed,
 * which the guest's run decides and a snapshot keeps), or inside the guest's console write
 * that completed an expect. Steps still waiting when the stream is closed are reported (a
 * warning line). The script's place (the step, how much of it is entered or matched, the
 * wait's end and its timer) is the taking machine's state from its beginning to its end, in
 * the record "backend/NAME" (backend.h): a snapshot taken mid-script restores into the same
 * script at that place (another script's place is refused, naming the step), so a run cut
 * by a snapshot and run on enters every event at the uncut run's time; a restore of a
 * snapshot without the record (taken before the script began, or of a run without it)
 * leaves the script where it is, its wait re-armed. Its digest (backend.h's `digest` op: of
 * its steps) names it in a recorder's log, and a replay refuses a world whose script
 * differs (record.h).
 *
 * The console. An expect watches the output of one console (uam_input_script_watch): a
 * chardev opened before the input stream and taken by a device of the same machine.
 */

/* From text (len bytes); `origin` names it in a refusal ("keys.txt"). NULL, with the refusal
 * "ORIGIN:LINE: what" in why[n] (logged instead when why is NULL): a line no step reads, an
 * unknown key, a character no key types, a number out of range, a time that does not fit;
 * or the name (logged). */
uam_input *uam_input_script_create(uam_world *w, const char *name, const char *text,
                                   size_t len, const char *origin, char *why, size_t n);
/* From the file at path; as uam_input_script_create, a file that cannot be read refused. */
uam_input *uam_input_script_open(uam_world *w, const char *name, const char *path, char *why,
                                 size_t n);
/* The console whose output an expect watches, before the script begins. UAM_ERR_INVALID (a
 * line): `in` is not a script, it began, the console was opened after it, or cd is NULL and
 * the script has an expect step (it would wait for ever). */
uam_status uam_input_script_watch(uam_input *in, uam_chardev *cd);
/* Whether the script's waits fit the machine that took its stream, once the world is sealed:
 * the frames it needs are declared, its places and conditions name what the machine has, and
 * the places can be hooked and watched as it maps memory now. false: "ORIGIN:LINE: what" in
 * why[n] (logged instead when why is NULL). A caller that loads an image, a snapshot or sets
 * symbols does so first; the script's rules are in the machine from then on. */
bool       uam_input_script_check(uam_input *in, char *why, size_t n);
/* The steps the script has not completed (0: it ended). */
size_t     uam_input_script_left(const uam_input *in);

#endif /* UAM_INPUT_H */
