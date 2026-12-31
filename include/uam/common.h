/*
 * uam/common.h - Basic types shared by every UAM module.
 *
 * This header has no dependencies beyond the C standard library. It defines
 * the status codes used across interfaces and a few bit-vector helpers that
 * implement the width rules of the IR (docs/uam-isa.md section 3.1).
 */
#ifndef UAM_COMMON_H
#define UAM_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Result of an operation that crosses a module interface. */
typedef enum uam_status {
    UAM_OK = 0,
    UAM_ERR_FAULT,      /* bus fault: unmapped physical address, device error */
    UAM_ERR_XLATE,      /* address translation fault: no valid mapping, protection,
                         * or an address the current privilege may not use */
    UAM_ERR_MISALIGNED, /* alignment violation on an ALIGNED access */
    UAM_ERR_ILLEGAL,    /* system register / operation not permitted */
    UAM_ERR_NOMEM,      /* host allocation failure */
    UAM_ERR_INVALID,    /* malformed input (bad IR, bad image, bad config) */
    UAM_ERR_REJECTED,   /* a fuzz input route cannot deliver this input (too long, wrong
                         * shape): the input's doing, not a harness error (uam/fuzz.h) */
    UAM_ERR_EXISTS,     /* a brick of that name is in the machine already (uam/brick.h) */
    UAM_ERR_SEALED,     /* the world is sealed: no brick is placed and nothing joined any
                         * more (uam/world.h) */
    UAM_ERR_UNCLAIMED,  /* a device's read or write op: this access is not the device's (its
                         * master does not see it here); the space serves it as one no
                         * region decodes (uam/device.h) */
} uam_status;

const char *uam_status_str(uam_status st);

/* All-ones mask for a width in bits (1..64). */
static inline uint64_t uam_mask(unsigned width)
{
    return width >= 64 ? ~UINT64_C(0) : (UINT64_C(1) << width) - 1;
}

/* Sign-extend the low `width` bits of v to 64 bits. */
static inline int64_t uam_sext(uint64_t v, unsigned width)
{
    if (width >= 64)
        return (int64_t)v;
    uint64_t sign = UINT64_C(1) << (width - 1);
    v &= uam_mask(width);
    return (int64_t)((v ^ sign) - sign);
}

/*
 * Version of the binary interface between libuam and code compiled against
 * these headers (boards, devices, host backends). Bump it whenever a public
 * struct's layout, an enum's values, or a public function's signature
 * changes. Entry points check it together with the struct sizes the caller
 * was compiled with (uam_abi_layout in uam/machine.h).
 */
#define UAM_ABI_VERSION 116u

/* The UAM_ABI_VERSION the library itself was built with. */
unsigned uam_abi_version(void);

#define UAM_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/*
 * Subscriber lists: what every instrument slot is built on (the bus's device and DMA
 * observers, a processor's observers, the exception and interrupt hooks), so that any
 * number of tools watch the same events without knowing of each other. Each slot has
 *
 *   int  uam_<thing>_add_<what>(owner, fn..., ctx);   returns an id >= 0, or -1
 *   void uam_<thing>_remove_<what>(owner, int id);
 *
 * Subscribers are called in the order they were added; removing one keeps the order of
 * the rest, and each user removes only the ids it got. A call round is one event handed
 * to every subscriber. Inside a round (from a subscriber of the same list, at any depth):
 * a removed subscriber is not called again, not even later in that round, and its entry
 * is reclaimed when the outermost round ends; a subscriber added is called from the next
 * round on. The code that calls a list tests `live` first, as cheap as a NULL test.
 */
typedef void (*uam_sub_fn)(void);   /* the list's own callback type, cast back by its caller */

typedef struct uam_sub {
    uam_sub_fn  fn;    /* the callback (NULL where the list holds structs in obj) */
    const void *obj;   /* a struct of callbacks (uam_cpu_observer), or NULL */
    void       *ctx;
    int         id;    /* < 0: removed inside a round, reclaimed when it ends */
} uam_sub;

typedef struct uam_subs {
    uam_sub  *v;
    uint32_t  n, cap;    /* entries, removed ones awaiting reclaim included */
    uint32_t  live;      /* subscribers: 0 means nothing to call */
    uint32_t  depth;     /* call rounds in progress */
    int       next_id;   /* every id handed out so far is below it */
} uam_subs;

/* Add a subscriber; returns its id (>= 0), or -1 when out of memory. */
int   uam_subs_add(uam_subs *s, uam_sub_fn fn, const void *obj, void *ctx);
/* Add a subscriber under a chosen id (>= 0, not in use on this list), so that one id can
 * stand for a subscription on several lists (a machine's processors). Returns id, or -1. */
int   uam_subs_add_id(uam_subs *s, int id, uam_sub_fn fn, const void *obj, void *ctx);
/* Remove a subscriber by id; false if the list has no such id. */
bool  uam_subs_remove(uam_subs *s, int id);
/* Free the list's storage (no round may be in progress). */
void  uam_subs_free(uam_subs *s);
void  uam_subs_reclaim_(uam_subs *s);

/* A call round: n = uam_subs_begin(s); entries [0, n) with uam_subs_at; uam_subs_end(s). */
static inline uint32_t uam_subs_begin(uam_subs *s)
{
    s->depth++;
    return s->n;
}

/* Entry i of the round, copied (a subscriber may add, which moves the array); false if it
 * was removed. */
static inline bool uam_subs_at(const uam_subs *s, uint32_t i, uam_sub *out)
{
    *out = s->v[i];
    return out->id >= 0;
}

static inline void uam_subs_end(uam_subs *s)
{
    if (!--s->depth && s->live != s->n)
        uam_subs_reclaim_(s);
}

/* Recover the enclosing struct from a pointer to one of its members. */
#define UAM_CONTAINER_OF(ptr, type, member) \
    ((type *)(void *)((char *)(ptr) - offsetof(type, member)))

/* Minimal logging used by all modules; writes to stderr. A line is printed when its level
 * is at or below the threshold (UAM_LOG_WARN by default). With the stamp on (the runner's
 * --log-stamp), each line made while a processor runs starts with where the guest stands:
 * "@ICOUNT" ("@ICOUNT:HART", the hart's name, for harts other than the machine's first).
 * The threshold and the stamp switch are process-wide and atomic: any thread may set or
 * read them at any time. A line is built in one buffer and written with one call, so the
 * lines of machines on two threads never interleave (docs/threads.md). */
typedef enum { UAM_LOG_ERROR, UAM_LOG_WARN, UAM_LOG_INFO, UAM_LOG_DEBUG } uam_log_level;
uam_log_level uam_log_get_threshold(void);
void          uam_log_set_threshold(uam_log_level lvl);
bool          uam_log_get_stamp(void);
void          uam_log_set_stamp(bool on);
void uam_log(uam_log_level lvl, const char *module, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/*
 * The origin of what is happening now, for diagnostics: the guest instruction a
 * processor is executing (exact while it makes a bus access, a system register access
 * or a helper call; between blocks - timers, interrupts, hooks - the next one to run) and the processor's
 * instruction count. A device's log line can then say which code touched it without the
 * device knowing anything about processors. A machine publishes its processors while
 * it runs (uam_machine_run); with nothing running (the loader, a debugger, the board being
 * built) uam_origin_get returns false.
 *
 * The provider is per host thread: each thread has its own (its own stack of nested
 * runs), and uam_origin_get answers for the processor running on the calling thread. A
 * thread that runs nothing (a host I/O thread, a signal handler on another thread) gets
 * false.
 */
typedef struct uam_origin {
    unsigned    cpu;      /* processor number (its index in its machine) */
    uint64_t    pc;       /* the instruction */
    uint64_t    icount;   /* that processor's instruction count */
    const char *machine;  /* its machine's name (NULL: a processor of no machine) */
    const char *hart;     /* its hart's name, "hart1" (NULL: a processor of no hart) */
} uam_origin;

typedef bool (*uam_origin_fn)(void *ctx, uam_origin *out);
bool   uam_origin_get(uam_origin *out);
/* Install the calling thread's provider; returns the previous one in *prev_fn / *prev_ctx
 * (may be NULL) so that a nested run can put it back. */
void   uam_origin_set_provider(uam_origin_fn fn, void *ctx, uam_origin_fn *prev_fn, void **prev_ctx);
/* " pc=0x... icount=N" (and " hart=NAME" for harts other than the machine's first) into
 * buf, or "" when nothing runs. Returns buf. */
char  *uam_origin_format(char *buf, size_t len);

#endif /* UAM_COMMON_H */
