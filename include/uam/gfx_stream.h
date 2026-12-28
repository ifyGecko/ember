/*
 * uam/gfx_stream.h - The calls of the 3D library (uam/gfx.h) as a stream of bytes: everything a
 * renderer outside needs to draw the same frames, and a reader of it (docs/gfx.md, "The capture
 * stream", has the format).
 *
 * A device model that draws with the library can have its calls written down:
 *
 *     uam_gfx_capture_begin(g, &(uam_gfx_capture){ .write = put, .peek = peek, .ctx = dev });
 *     ...uam_gfx_clear, uam_gfx_draw as ever...
 *     uam_gfx_capture_present(g, &front, now);     the guest shows a surface
 *     uam_gfx_capture_end(g);
 *
 * With a world's stream "/gfx" (uam-run --gfx SINK) uam/dev/gfx_capture.h does the first line.
 *
 * Output only. Nothing comes back: a call draws the same bytes and gives the same counts and
 * status with a capture as without, so no guest can tell, and the stream is left out of all that a
 * device saves. What the capture itself reads of memory it reads through `peek`.
 *
 * The stream is a function of the calls and of memory at each: two runs that make the same calls
 * over the same memory write the same bytes, on every host.
 *
 * The reader (uam_gfx_reader) takes the bytes in pieces of any size, keeps the memory, state and
 * programs they describe, and calls a player for each clear, draw and present: over the library
 * itself, which gives the frames of the run to the bit, or over a host's graphics interface. It
 * takes hostile bytes: what is not a stream is refused, with a reason, and the player is given
 * well-formed calls only.
 *
 * Dependencies: gfx.h, gfx_ir.h.
 */
#ifndef UAM_GFX_STREAM_H
#define UAM_GFX_STREAM_H

#include "uam/gfx.h"
#include "uam/gfx_ir.h"

/* ---- the format -------------------------------------------------------------------------------- */

#define UAM_GFX_STREAM_VERSION     1u
#define UAM_GFX_STREAM_HEADER      16u          /* bytes: "UAMG", the version, flags, 0 */
#define UAM_GFX_STREAM_ONLY        1u           /* a flag: the run drew nothing itself */
#define UAM_GFX_STREAM_MAX_RECORD  (1u << 18)   /* a record's largest payload */
#define UAM_GFX_STREAM_MAX_DATA    (1u << 16)   /* bytes of memory one record speaks of */
#define UAM_GFX_STREAM_PROGRAMS    256u         /* program slots */

/* A record: its type and its payload's length, two 32-bit words, then the payload. All numbers are
 * little-endian; a value is its binary32 bits. */
enum uam_gfx_record {
    UAM_GFX_REC_RESET = 1,      /* forget everything: what follows does not build on it */
    UAM_GFX_REC_MEMORY,         /* bytes at an address, as the run's memory has them */
    UAM_GFX_REC_FILL,           /* the same byte, many times */
    UAM_GFX_REC_HOLE,           /* no memory there: a read fails and gives zeros, a write is lost */
    UAM_GFX_REC_RASTER,         /* parts of the state, each as a whole */
    UAM_GFX_REC_OUTPUT,
    UAM_GFX_REC_SURFACE,
    UAM_GFX_REC_STREAM,
    UAM_GFX_REC_TEXTURE,
    UAM_GFX_REC_PROGRAM,        /* a program into a slot */
    UAM_GFX_REC_CONSTS,         /* constants of a stage */
    UAM_GFX_REC_INPUTS,         /* the next draw's own vertices */
    UAM_GFX_REC_CLEAR,
    UAM_GFX_REC_DRAW,
    UAM_GFX_REC_PRESENT,        /* a surface is shown: a frame, with its time */
    UAM_GFX_REC_END,            /* the last record, with the number of those before it */
};

/* ---- writing --------------------------------------------------------------------------------------- */

typedef struct uam_gfx_capture {
    /* The next n bytes of the stream; false: it is closed, and nothing more is asked for or
     * read. It may wait: the machine's time stands still. */
    bool (*write)(void *ctx, const void *bytes, size_t n);
    /* Optional: a frame is complete: do not keep it back. */
    void (*flush)(void *ctx);
    /* n bytes of the memory uam_gfx_mem.read reaches, with nobody told; false: some of them are not
     * there. Memory is there or not in whole pieces of 64 bytes at least, aligned. */
    bool (*peek)(void *ctx, uint64_t addr, void *buf, size_t n);
    /* Optional: the host has no memory left for the capture. The stream stops here, unfinished. */
    void (*failed)(void *ctx);
    /* Optional: the capture ended (uam_gfx_capture_end): none of these is called any more. */
    void (*ended)(void *ctx);
    void *ctx;
} uam_gfx_capture;

/* Write g's calls from now on to `c` (copied), a header first. UAM_ERR_INVALID: a callback is
 * missing, or g has a capture; UAM_ERR_NOMEM. */
uam_status uam_gfx_capture_begin(uam_gfx *g, const uam_gfx_capture *c);
/* The guest shows `s` at `time`, on the clock of its machine. With no capture, or with an s
 * that uam_gfx_read would refuse, nothing. */
void       uam_gfx_capture_present(uam_gfx *g, const uam_gfx_surface *s, uint64_t time);
/* The run went elsewhere (a device's restore op calls this): the next call begins a stream that
 * builds on nothing before it, with a RESET record. With no capture nothing. */
void       uam_gfx_capture_resync(uam_gfx *g);
/* The stream's last record. uam_gfx_destroy does this too. */
void       uam_gfx_capture_end(uam_gfx *g);

/* A context that draws nothing (`on`): uam_gfx_draw and uam_gfx_clear check their calls, write them
 * to the capture if there is one, and touch no memory. A draw gives 1 sample if it has a whole
 * triangle, else 0, and never a fault. WRONG for a guest that reads its pixels back, or that
 * counts them: it finds what it wrote itself. The pictures are then the reader's alone. To be
 * set before the first call, and to be a machine of its own in name (docs/gfx.md). */
void       uam_gfx_set_capture_only(uam_gfx *g, bool on);

/* ---- reading ---------------------------------------------------------------------------------------- */

typedef struct uam_gfx_reader uam_gfx_reader;

/* What the reader calls, in the stream's order. The state, programs, constants and vertices are the
 * reader's and hold until the call returns, but for a program (below). Any may be NULL. */
typedef struct uam_gfx_player {
    void *ctx;
    /* Forget all memory: what was drawn is gone too. */
    void (*reset)(void *ctx);
    /* Memory at addr on, n bytes, is now what uam_gfx_reader_mem reads: the guest wrote there, or a
     * call names it for the first time. A player that keeps pixels elsewhere takes them from there. */
    void (*memory)(void *ctx, uint64_t addr, uint64_t n);
    /* `p` can be named by draws (made), or is about to be destroyed (not made). */
    void (*program)(void *ctx, const uam_gfx_program *p, bool made);
    /* Calls the library would take: as uam_gfx_clear, uam_gfx_draw. */
    void (*clear)(void *ctx, const uam_gfx_state *s, unsigned what, const float rgba[4],
                  uint32_t zs);
    void (*draw)(void *ctx, const uam_gfx_state *s, const uam_gfx_program *vp,
                 const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d);
    void (*present)(void *ctx, uint64_t time, const uam_gfx_surface *s);
    /* What the reader refuses: more bytes of memory at once than this (0: 2^30), a draw of more
     * vertices (0: 2^24). They bound what bytes that look like a stream can ask for. */
    uint64_t max_memory;
    uint32_t max_vertices;
} uam_gfx_player;

/* NULL: out of memory. */
uam_gfx_reader *uam_gfx_reader_create(const uam_gfx_player *p);
void            uam_gfx_reader_destroy(uam_gfx_reader *r);      /* NULL: nothing */
/* The next n bytes. UAM_OK; UAM_ERR_INVALID: they are not a stream's, or not of this version;
 * UAM_ERR_NOMEM. After an error every call returns it again and nothing is played. */
uam_status      uam_gfx_reader_feed(uam_gfx_reader *r, const void *bytes, size_t n);
/* The last record was read: false at the end of the bytes means that some are missing. */
bool            uam_gfx_reader_ended(const uam_gfx_reader *r);
/* Why it stopped, or NULL; the records read whole, which is the number of the one it is in. */
const char     *uam_gfx_reader_error(const uam_gfx_reader *r);
uint64_t        uam_gfx_reader_records(const uam_gfx_reader *r);
uint32_t        uam_gfx_reader_flags(const uam_gfx_reader *r);  /* the header's */
/* The memory the stream describes, for a context of the library or a player's own reads. Reads and
 * writes fail in a hole. A read of a byte the stream never spoke of gives 0 and is counted: a stream
 * that is whole has none. */
uam_gfx_mem     uam_gfx_reader_mem(uam_gfx_reader *r);
uint64_t        uam_gfx_reader_unknown(const uam_gfx_reader *r);

#endif /* UAM_GFX_STREAM_H */
