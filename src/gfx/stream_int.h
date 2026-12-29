/*
 * stream_int.h - Shared by the capture (capture.c) and the reader (reader.c) of the 3D library's
 * stream (uam/gfx_stream.h): the encoding of each record, and an image of memory.
 */
#ifndef UAM_GFX_STREAM_INT_H
#define UAM_GFX_STREAM_INT_H

#include "uam/gfx_stream.h"

#include "gfx_int.h"

/* ---- encoding ------------------------------------------------------------------------------ */

/* One function a structure reads and writes it, so that the two cannot differ. Reading past the end
 * sets `bad` and gives zeros. */
typedef struct uam_gfxi_io {
    uint8_t       *out;         /* writing: where to; NULL: reading */
    const uint8_t *in;
    size_t         left;        /* bytes there, or room */
    bool           bad;
} uam_gfxi_io;

void uam_gfxi_x8(uam_gfxi_io *x, uint8_t *v);
void uam_gfxi_x16(uam_gfxi_io *x, uint16_t *v);
void uam_gfxi_x32(uam_gfxi_io *x, uint32_t *v);
void uam_gfxi_x64(uam_gfxi_io *x, uint64_t *v);
void uam_gfxi_xf(uam_gfxi_io *x, float *v, unsigned n);     /* n values, their bits */

/* The state is cut into parts, each a record of its own. */
#define UAM_GFXI_PARTS    (2u + UAM_GFX_MAX_COLOR + 1u + UAM_GFX_MAX_INPUTS + UAM_GFX_MAX_UNITS)
#define UAM_GFXI_MAX_PART 72u
/* Part n's record type, and its number among those of the type. */
unsigned uam_gfxi_part(unsigned n, uint8_t *index);
/* ... its part number from them; UAM_GFXI_PARTS: none such. */
unsigned uam_gfxi_part_of(unsigned type, unsigned index);
void uam_gfxi_x_part(uam_gfxi_io *x, uam_gfx_state *s, unsigned n);
void uam_gfxi_x_surface(uam_gfxi_io *x, uam_gfx_surface *s);
#define UAM_GFXI_INS_BYTES 40u
void uam_gfxi_x_ins(uam_gfxi_io *x, uam_gfx_ins *in);
/* A DRAW record's payload: vp and fp are 0, or 1 + a slot. `fixed` follows if there is one. */
typedef struct uam_gfxi_draw_rec {
    uint16_t vp, fp;
    uint8_t  prim, ninputs, has_fixed;
    uint32_t count, first, instance;
    uam_gfx_indices index;
} uam_gfxi_draw_rec;
#define UAM_GFXI_DRAW_BYTES 32u
void uam_gfxi_x_draw(uam_gfxi_io *x, uam_gfxi_draw_rec *d);

/* ---- an image of memory ---------------------------------------------------------------------- */

/* Of each byte of 2^64: its value; that it is not there (a hole); or nothing. */
#define UAM_GFXI_PAGE 4096u
typedef struct uam_gfxi_page_bytes {
    uint8_t  data[UAM_GFXI_PAGE];
    uint64_t known[UAM_GFXI_PAGE / 64], hole[UAM_GFXI_PAGE / 64];   /* a bit a byte, never both */
} uam_gfxi_page_bytes;
typedef struct uam_gfxi_page {
    struct uam_gfxi_page *next;     /* of its bucket */
    uint64_t base;
    uam_gfxi_page_bytes *b;         /* NULL: all alike */
    bool     hole;                  /* with b NULL: all a hole; else nothing is known */
    uint32_t lo, hi;                /* the capture's: [lo, hi) was compared in call `call` */
    uint64_t call;
} uam_gfxi_page;
typedef struct uam_gfxi_image {
    uam_gfxi_page **bucket;
    uam_gfxi_page  *last;           /* found last */
    size_t   nbuckets, npages;
    uint64_t used, limit;           /* bytes allocated for pages, and how many may be; 0: any */
    bool     full;                  /* out of memory, or over the limit: it is no longer right */
} uam_gfxi_image;

void uam_gfxi_image_clear(uam_gfxi_image *m);
/* The page of an address; made if `make` (NULL: `full`, now), else NULL if there is none. */
uam_gfxi_page *uam_gfxi_image_page(uam_gfxi_image *m, uint64_t addr, bool make);
/* n bytes from addr on, which do not run past 2^64. `bytes` NULL: each is `value`. */
void uam_gfxi_image_set(uam_gfxi_image *m, uint64_t addr, const uint8_t *bytes, uint8_t value,
                        size_t n);
void uam_gfxi_image_hole(uam_gfxi_image *m, uint64_t addr, size_t n);
void uam_gfxi_image_forget(uam_gfxi_image *m, uint64_t addr, size_t n);
/* false: some are a hole, or past 2^64. A byte of which nothing is known is 0 and counts in
 * *unknown. */
bool uam_gfxi_image_read(uam_gfxi_image *m, uint64_t addr, void *buf, size_t n, uint64_t *unknown);

/* Whether every bit of [lo, hi) is set; whether any is. */
bool uam_gfxi_bits_all(const uint64_t *w, unsigned lo, unsigned hi);
bool uam_gfxi_bits_any(const uint64_t *w, unsigned lo, unsigned hi);

#endif /* UAM_GFX_STREAM_INT_H */
