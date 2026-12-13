/*
 * vga.c - VGA-compatible display adapter (uam/dev/vga.h).
 *
 * Display memory is stored with the four planes interleaved: plane p's byte at
 * offset o is vram[o * 4 + p], so chain-4 addressing (mode 13h) is the linear
 * address itself.
 *
 * The I/O ports are a register table (uam/regs.h), the sequencer's, graphics
 * controller's, CRT controller's and attribute controller's data ports windows into
 * their files: reset, the register listing and the names tools show come from it.
 * Every access is served by the device's own ops in front of the table (a BIOS sets a
 * mode through the index/data pairs, a driver polls input status 1), and a peek by the
 * device's own read without its side effects.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/vga.h"
#include "uam/regs.h"

typedef struct vga {
    uam_reg_device io;            /* first, owns the state: a table device is a device */
    uam_device     mem;
    uam_pci_func   fn;
    uint8_t        misc, vss, feature;
    uint8_t        seq_idx, seq[8];
    uint8_t        crtc_idx, crtc[0x20];
    uint8_t        gc_idx, gc[16];
    uint8_t        attr_idx, attr[0x20];
    bool           attr_ff;       /* attribute controller: next write is data */
    uint8_t        dac_mask, dac_state, dac_rd, dac_wr, dac_sub;
    uint8_t        dac[256][3];
    uint8_t        latch[4];
    uint32_t       status_reads;  /* input status 1 reads: the retrace pattern */
    uint8_t        vram[UAM_VGA_VRAM_SIZE];
} vga;

static vga *from_io(uam_device *d)  { return UAM_CONTAINER_OF(d, vga, io.dev); }
static vga *from_mem(uam_device *d) { return UAM_CONTAINER_OF(d, vga, mem); }

/* ---- ports ------------------------------------------------------------------ */

static bool color(const vga *v) { return v->misc & 1; }

/* A port's value; `peek` leaves the attribute flip-flop, the status pattern and the DAC's
 * read position where they are. Inline in both callers: the guest's path keeps its own. */
static inline __attribute__((always_inline)) uint8_t port_get(vga *v, unsigned port, bool peek)
{
    if (((port == 0x3B4 || port == 0x3B5 || port == 0x3BA) && color(v)) ||
        ((port == 0x3D4 || port == 0x3D5 || port == 0x3DA) && !color(v)))
        return 0xFF;
    switch (port) {
    case 0x3C0: return v->attr_idx;
    case 0x3C1: return v->attr[v->attr_idx & 0x1F];
    case 0x3C2: return 0x10;                            /* switch sense: a colour display */
    case 0x3C3: return v->vss;
    case 0x3C4: return v->seq_idx;
    case 0x3C5: return v->seq[v->seq_idx & 7];
    case 0x3C6: return v->dac_mask;
    case 0x3C7: return v->dac_state;
    case 0x3C8: return v->dac_wr;
    case 0x3C9: {
        uint8_t b = v->dac[v->dac_rd][v->dac_sub];
        if (peek)
            return b;
        if (++v->dac_sub == 3) {
            v->dac_sub = 0;
            v->dac_rd++;
        }
        return b;
    }
    case 0x3CA: return v->feature;
    case 0x3CC: return v->misc;
    case 0x3CE: return v->gc_idx;
    case 0x3CF: return v->gc[v->gc_idx & 15];
    case 0x3B4: case 0x3D4: return v->crtc_idx;
    case 0x3B5: case 0x3D5: return v->crtc_idx < 0x19 ? v->crtc[v->crtc_idx] : 0xFF;
    case 0x3BA: case 0x3DA: {                           /* input status 1 */
        uint32_t n = v->status_reads;
        if (!peek) {
            v->attr_ff = false;
            v->status_reads++;
        }
        return (uint8_t)((n & 1) | ((n & 4) ? 0x08 : 0));   /* blanking, vertical retrace */
    }
    default: return 0xFF;
    }
}

static inline __attribute__((always_inline)) uint8_t port_read(vga *v, unsigned port)
{
    return port_get(v, port, false);
}

/* Inline in each caller too: the table's callbacks share it with the guest's path. */
static inline __attribute__((always_inline)) void port_write(vga *v, unsigned port, uint8_t b)
{
    if (((port == 0x3B4 || port == 0x3B5 || port == 0x3BA) && color(v)) ||
        ((port == 0x3D4 || port == 0x3D5 || port == 0x3DA) && !color(v)))
        return;
    switch (port) {
    case 0x3C0:
        if (!v->attr_ff)
            v->attr_idx = b & 0x3F;
        else if ((v->attr_idx & 0x1F) < 0x15)
            v->attr[v->attr_idx & 0x1F] = b;
        v->attr_ff = !v->attr_ff;
        break;
    case 0x3C2: v->misc = b; break;
    case 0x3C3: v->vss = b; break;
    case 0x3C4: v->seq_idx = b; break;
    case 0x3C5: if ((v->seq_idx & 7) < 5) v->seq[v->seq_idx & 7] = b; break;
    case 0x3C6: v->dac_mask = b; break;
    case 0x3C7: v->dac_rd = b; v->dac_sub = 0; v->dac_state = 0x03; break;
    case 0x3C8: v->dac_wr = b; v->dac_sub = 0; v->dac_state = 0x00; break;
    case 0x3C9:
        v->dac[v->dac_wr][v->dac_sub] = b & 0x3F;
        if (++v->dac_sub == 3) {
            v->dac_sub = 0;
            v->dac_wr++;
        }
        break;
    case 0x3CE: v->gc_idx = b; break;
    case 0x3CF: if ((v->gc_idx & 15) < 9) v->gc[v->gc_idx & 15] = b; break;
    case 0x3B4: case 0x3D4: v->crtc_idx = b; break;
    case 0x3B5: case 0x3D5: {
        unsigned i = v->crtc_idx;
        if (i >= 0x19)
            break;
        if ((v->crtc[0x11] & 0x80) && i <= 7) {         /* write protected; overflow bit 4 is not */
            if (i == 7)
                v->crtc[7] = (uint8_t)((v->crtc[7] & ~0x10) | (b & 0x10));
            break;
        }
        v->crtc[i] = b;
        break;
    }
    case 0x3BA: case 0x3DA: v->feature = b; break;
    default: break;
    }
}

static uam_status io_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    vga *v = from_io(d);
    *val = 0;
    for (unsigned i = 0; i < size; i++)
        *val |= (uint64_t)port_read(v, 0x3B0 + (unsigned)off + i) << (8 * i);
    return UAM_OK;
}

static uam_status io_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    vga *v = from_io(d);
    *val = 0;
    for (unsigned i = 0; i < size; i++)
        *val |= (uint64_t)port_get(v, 0x3B0 + (unsigned)off + i, true) << (8 * i);
    return UAM_OK;
}

static uam_status io_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    vga *v = from_io(d);
    for (unsigned i = 0; i < size; i++)
        port_write(v, 0x3B0 + (unsigned)off + i, (uint8_t)(val >> (8 * i)));
    return UAM_OK;
}

/* ---- display memory ----------------------------------------------------------- */

/* The offset into the memory map's window, or -1 if the address is not mapped. */
static long window(const vga *v, uint64_t off)
{
    static const uint32_t base[4] = { 0x00000, 0x00000, 0x10000, 0x18000 };
    static const uint32_t size[4] = { 0x20000, 0x10000, 0x08000, 0x08000 };
    unsigned m = (v->gc[6] >> 2) & 3;
    if (off < base[m] || off >= base[m] + size[m])
        return -1;
    return (long)(off - base[m]);
}

static uint8_t *plane(vga *v, uint32_t o, unsigned p) { return &v->vram[((o & 0xFFFF) << 2) | p]; }

/* A read of the memory window; `latch` loads the plane latches as the
 * hardware does (a peek leaves them alone). */
static uint8_t mem_read8(vga *v, uint64_t off, bool latch)
{
    long r = window(v, off);
    if (r < 0)
        return 0xFF;
    uint32_t a = (uint32_t)r;
    if (v->seq[4] & 0x08)                               /* chain-4 */
        return *plane(v, a >> 2, a & 3);
    if (!(v->seq[4] & 0x04))                            /* odd/even */
        return *plane(v, a & ~1u, (v->gc[4] & 2) | (a & 1));
    uint8_t lat[4];
    for (unsigned p = 0; p < 4; p++)
        lat[p] = *plane(v, a, p);
    if (latch)
        memcpy(v->latch, lat, sizeof(lat));
    if (!(v->gc[5] & 0x08))                             /* read mode 0 */
        return lat[v->gc[4] & 3];
    uint8_t r1 = 0;                                     /* read mode 1: colour compare */
    for (unsigned bit = 0; bit < 8; bit++) {
        bool match = true;
        for (unsigned p = 0; p < 4; p++)
            if ((v->gc[7] >> p) & 1)
                match &= ((lat[p] >> bit) & 1) == ((v->gc[2] >> p) & 1);
        if (match)
            r1 |= (uint8_t)(1u << bit);
    }
    return r1;
}

static uint8_t alu(const vga *v, uint8_t val, unsigned p)
{
    switch ((v->gc[3] >> 3) & 3) {
    case 1:  return val & v->latch[p];
    case 2:  return val | v->latch[p];
    case 3:  return val ^ v->latch[p];
    default: return val;
    }
}

static void mem_write8(vga *v, uint64_t off, uint8_t b)
{
    long r = window(v, off);
    if (r < 0)
        return;
    uint32_t a = (uint32_t)r;
    uint8_t mask = v->seq[2] & 0x0F;
    if (v->seq[4] & 0x08) {                             /* chain-4 */
        if (mask & (1u << (a & 3)))
            *plane(v, a >> 2, a & 3) = b;
        return;
    }
    if (!(v->seq[4] & 0x04)) {                          /* odd/even */
        unsigned p = a & 1;
        for (unsigned q = p; q < 4; q += 2)
            if (mask & (1u << q))
                *plane(v, a & ~1u, q) = b;
        return;
    }
    unsigned rot = v->gc[3] & 7;
    uint8_t data = (uint8_t)((b >> rot) | (b << ((8 - rot) & 7)));
    uint8_t bitmask = v->gc[8];
    for (unsigned p = 0; p < 4; p++) {
        if (!(mask & (1u << p)))
            continue;
        uint8_t res;
        uint8_t sr = ((v->gc[0] >> p) & 1) ? 0xFF : 0x00;
        switch (v->gc[5] & 3) {
        case 0: {
            uint8_t val = ((v->gc[1] >> p) & 1) ? sr : data;
            res = (uint8_t)((alu(v, val, p) & bitmask) | (v->latch[p] & ~bitmask));
            break;
        }
        case 1:
            res = v->latch[p];
            break;
        case 2: {
            uint8_t val = ((b >> p) & 1) ? 0xFF : 0x00;
            res = (uint8_t)((alu(v, val, p) & bitmask) | (v->latch[p] & ~bitmask));
            break;
        }
        default: {
            uint8_t m = data & bitmask;
            res = (uint8_t)((sr & m) | (v->latch[p] & ~m));
            break;
        }
        }
        *plane(v, a, p) = res;
    }
}

static uam_status mem_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    vga *v = from_mem(d);
    *val = 0;
    for (unsigned i = 0; i < size; i++)
        *val |= (uint64_t)mem_read8(v, off + i, true) << (8 * i);
    return UAM_OK;
}

static uam_status mem_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    vga *v = from_mem(d);
    *val = 0;
    for (unsigned i = 0; i < size; i++)
        *val |= (uint64_t)mem_read8(v, off + i, false) << (8 * i);
    return UAM_OK;
}

static uam_status mem_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    vga *v = from_mem(d);
    for (unsigned i = 0; i < size; i++)
        mem_write8(v, off + i, (uint8_t)(val >> (8 * i)));
    return UAM_OK;
}

/* ---- the display, for the host ----------------------------------------------- */

static unsigned vertical_lines(const vga *v)
{
    return (v->crtc[0x12] | (unsigned)(v->crtc[7] & 0x02) << 7 | (unsigned)(v->crtc[7] & 0x40) << 3) + 1;
}

static uint32_t start_address(const vga *v) { return (uint32_t)v->crtc[0x0C] << 8 | v->crtc[0x0D]; }

/* The memory address of character counter value `n` (byte, word or dword mode). */
static uint32_t crtc_addr(const vga *v, uint32_t n)
{
    if (v->crtc[0x14] & 0x40) return n << 2;
    if (!(v->crtc[0x17] & 0x40)) return n << 1;
    return n;
}

bool uam_vga_text_mode(uam_device *d, unsigned *cols, unsigned *rows)
{
    vga *v = from_io(d);
    unsigned ch = (v->crtc[9] & 0x1F) + 1;
    if (cols) *cols = v->crtc[1] + 1u;
    if (rows) *rows = vertical_lines(v) / ch;
    return !(v->gc[6] & 1);
}

unsigned uam_vga_text(uam_device *d, uint16_t *cells, unsigned max)
{
    vga *v = from_io(d);
    unsigned cols, rows;
    uam_vga_text_mode(d, &cols, &rows);
    uint32_t pitch = v->crtc[0x13] * 2u, start = start_address(v);
    unsigned n = 0;
    for (unsigned r = 0; r < rows; r++)
        for (unsigned c = 0; c < cols && n < max; c++) {
            uint32_t a = crtc_addr(v, start + r * pitch + c);
            cells[n++] = (uint16_t)(*plane(v, a, 0) | *plane(v, a, 1) << 8);
        }
    return n;
}

void uam_vga_text_dump(uam_device *d, FILE *out)
{
    unsigned cols, rows;
    uam_vga_text_mode(d, &cols, &rows);
    if (cols > 256 || rows > 128)
        return;
    uint16_t cells[256 * 128];
    unsigned n = uam_vga_text(d, cells, cols * rows);
    for (unsigned r = 0; r * cols < n; r++) {
        char line[257];
        unsigned len = 0;
        for (unsigned c = 0; c < cols; c++) {
            uint8_t ch = (uint8_t)cells[r * cols + c];
            line[c] = ch >= 0x20 && ch < 0x7F ? (char)ch : ch == 0 ? ' ' : '.';
            if (line[c] != ' ')
                len = c + 1;
        }
        line[len] = 0;
        fprintf(out, "%s\n", line);
    }
}

/* An attribute-controller colour (0-15) to RGB through the palette and the DAC. */
static uint32_t rgb_of(const vga *v, unsigned dac_index)
{
    const uint8_t *e = v->dac[dac_index & v->dac_mask];
    return (uint32_t)(e[0] * 255 / 63) << 16 | (uint32_t)(e[1] * 255 / 63) << 8 | (uint32_t)(e[2] * 255 / 63);
}

static uint32_t attr_rgb(const vga *v, unsigned c)
{
    uint8_t pal = v->attr[c & 0x0F];
    unsigned idx = (v->attr[0x10] & 0x80) ? ((pal & 0x0F) | (v->attr[0x14] & 0x0F) << 4)
                                          : ((pal & 0x3F) | (v->attr[0x14] & 0x0C) << 4);
    return rgb_of(v, idx);
}

const uint8_t *uam_vga_vram(uam_device *d) { return from_io(d)->vram; }

bool uam_vga_render(uam_device *d, uint32_t *rgb, unsigned maxw, unsigned maxh, unsigned *w,
                    unsigned *h)
{
    vga *v = from_io(d);
    unsigned scan = (v->crtc[9] & 0x1F) + 1, dbl = (v->crtc[9] & 0x80) ? 2 : 1;
    uint32_t start = start_address(v), pitch = v->crtc[0x13] * 2u;
    if (!(v->gc[6] & 1)) {                              /* text, 8-dot characters */
        unsigned cols = v->crtc[1] + 1u, rows = vertical_lines(v) / scan;
        *w = cols * 8;
        *h = rows * scan;
        if (*w > maxw || *h > maxh)
            return false;
        static const uint32_t map_off[8] = { 0x0000, 0x4000, 0x8000, 0xC000, 0x2000, 0x6000, 0xA000, 0xE000 };
        unsigned sa = ((v->seq[3] >> 2) & 3) | ((v->seq[3] >> 3) & 4);
        unsigned sb = (v->seq[3] & 3) | ((v->seq[3] >> 2) & 4);
        for (unsigned r = 0; r < rows; r++)
            for (unsigned c = 0; c < cols; c++) {
                uint32_t a = crtc_addr(v, start + r * pitch + c);
                uint8_t ch = *plane(v, a, 0), at = *plane(v, a, 1);
                uint32_t font = map_off[(at & 0x08) ? sa : sb] + ch * 32u;
                uint32_t fg = attr_rgb(v, at & 0x0F);
                uint32_t bg = attr_rgb(v, (v->attr[0x10] & 0x08) ? (at >> 4) & 7 : at >> 4);
                for (unsigned y = 0; y < scan; y++) {
                    uint8_t bits = *plane(v, font + y, 2);
                    for (unsigned x = 0; x < 8; x++)
                        rgb[(r * scan + y) * *w + c * 8 + x] = (bits & (0x80 >> x)) ? fg : bg;
                }
            }
        return true;
    }
    unsigned lines = vertical_lines(v) / (v->crtc[9] & 0x80 ? 2 : 1) / ((v->crtc[9] & 0x1F) + 1);
    (void)dbl;
    if (v->attr[0x10] & 0x40) {                         /* 256 colours, chain-4 */
        *w = (v->crtc[1] + 1u) * 4;
        *h = lines;
        if (*w > maxw || *h > maxh)
            return false;
        for (unsigned y = 0; y < *h; y++)
            for (unsigned x = 0; x < *w; x++)
                rgb[y * *w + x] = rgb_of(v, v->vram[(start * 4 + y * pitch * 4 + x) & (UAM_VGA_VRAM_SIZE - 1)]);
        return true;
    }
    if (v->gc[5] & 0x60)                                /* the CGA-compatible shift modes */
        return false;
    *w = (v->crtc[1] + 1u) * 8;                         /* 16 colours, planar */
    *h = lines;
    if (*w > maxw || *h > maxh)
        return false;
    for (unsigned y = 0; y < *h; y++)
        for (unsigned x = 0; x < *w; x++) {
            uint32_t o = start + y * pitch + x / 8;
            unsigned bit = 7 - (x & 7), c = 0;
            for (unsigned p = 0; p < 4; p++)
                c |= ((*plane(v, o, p) >> bit) & 1u) << p;
            rgb[y * *w + x] = attr_rgb(v, c & v->attr[0x12]);
        }
    return true;
}

/* ---- the register table --------------------------------------------------------- */

static vga *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, vga, io); }

/* Input status 1: a read clears the attribute flip-flop and steps the retrace pattern. */
static uam_status status1_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)i;
    *val = port_read(of_rd(rd), 0x3B0 + r->off);
    return UAM_OK;
}

static uam_status status1_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)i;
    *val = port_get(of_rd(rd), 0x3B0 + r->off, true);
    return UAM_OK;
}

/* The attribute controller's port: index and data by its flip-flop. */
static uam_status attr_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    port_write(of_rd(rd), 0x3C0, (uint8_t)val);
    return UAM_OK;
}

/* The DAC: an index written starts a colour's three components; the data port steps
 * through them and on to the next colour. */
static uam_status dac_index_written(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                    uint64_t old, uint64_t val, uint64_t mask)
{
    (void)i; (void)old; (void)mask;
    port_write(of_rd(rd), 0x3B0 + r->off, (uint8_t)val);
    return UAM_OK;
}

static uam_status dac_data_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = port_read(of_rd(rd), 0x3C9);
    return UAM_OK;
}

static uam_status dac_data_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = port_get(of_rd(rd), 0x3C9, true);
    return UAM_OK;
}

static uam_status dac_data_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                                 uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    port_write(of_rd(rd), 0x3C9, (uint8_t)val);
    return UAM_OK;
}

/* CRTC registers 0-7 while VSYNC_END's PROTECT is set: the write is undone, but for
 * OVERFLOW's bit 4 (line compare bit 8). */
static uam_status crtc_protected(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                                 uint64_t val, uint64_t mask)
{
    (void)i; (void)mask;
    vga *v = of_rd(rd);
    if (v->crtc[0x11] & 0x80)
        v->crtc[r->off] = r->off == 7 ? (uint8_t)((old & ~0x10u) | (val & 0x10))
                                      : (uint8_t)old;
    return UAM_OK;
}

/* Ports no register answers (and the inactive monochrome or colour set, a CRT controller
 * index past its registers): read 0xFF, writes ignored. */
static uam_status ff_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)rd; (void)r; (void)i;
    *val = 0xFF;
    return UAM_OK;
}

static uam_status ignore_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)rd; (void)r; (void)i; (void)old; (void)val; (void)mask;
    return UAM_OK;
}

#define FILE_REG(nm, file, i, rst, wm) \
    { .name = nm, .off = (i), .width = 1, .store = UAM_REG_INT, \
      .at = offsetof(vga, file) + (i), .swidth = 1, .reset = (rst), .wmask = (wm) }

static const uam_field reset_fields[] = { { "AR_N", 0, 1 }, { "SR_N", 1, 1 } };
static const uam_field memmode_fields[] = {
    { "EXT_MEM", 1, 1 }, { "OE_DIS", 2, 1 }, { "CHAIN4", 3, 1 },
};

/* The sequencer (index & 7): registers 5-7 read back what they hold and take no writes. */
static const uam_reg seq_regs[] = {
    { .name = "RESET", .off = 0, .width = 1, .store = UAM_REG_INT, .at = offsetof(vga, seq),
      .swidth = 1, .wmask = 0xFF, .fields = reset_fields, .nfields = 2 },
    FILE_REG("CLOCKING_MODE", seq, 1, 0, 0xFF),
    FILE_REG("MAP_MASK", seq, 2, 0x0F, 0xFF),
    FILE_REG("CHAR_MAP_SELECT", seq, 3, 0, 0xFF),
    { .name = "MEMORY_MODE", .off = 4, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(vga, seq) + 4, .swidth = 1, .reset = 0x04, .wmask = 0xFF,
      .fields = memmode_fields, .nfields = 3 },
    FILE_REG("SR05", seq, 5, 0, 0), FILE_REG("SR06", seq, 6, 0, 0), FILE_REG("SR07", seq, 7, 0, 0),
};

static const uam_reg_table seq_table = {
    .name = "vga-sequencer", .regs = seq_regs, .nregs = sizeof(seq_regs) / sizeof(seq_regs[0]),
};

static const uam_field gcmode_fields[] = {
    { "WRITE_MODE", 0, 2 }, { "READ_MODE", 3, 1 }, { "HOST_OE", 4, 1 }, { "SHIFT", 5, 2 },
};
static const uam_field gcmisc_fields[] = {
    { "ALPHA_DIS", 0, 1 }, { "CHAIN_OE", 1, 1 }, { "MEMORY_MAP", 2, 2 },
};

/* The graphics controller (index & 15): registers 9-15 read back, take no writes. */
static const uam_reg gc_regs[] = {
    FILE_REG("SET_RESET", gc, 0, 0, 0xFF),
    FILE_REG("ENABLE_SET_RESET", gc, 1, 0, 0xFF),
    FILE_REG("COLOR_COMPARE", gc, 2, 0, 0xFF),
    FILE_REG("DATA_ROTATE", gc, 3, 0, 0xFF),
    FILE_REG("READ_MAP_SELECT", gc, 4, 0, 0xFF),
    { .name = "MODE", .off = 5, .width = 1, .store = UAM_REG_INT, .at = offsetof(vga, gc) + 5,
      .swidth = 1, .wmask = 0xFF, .fields = gcmode_fields, .nfields = 4 },
    { .name = "MISC", .off = 6, .width = 1, .store = UAM_REG_INT, .at = offsetof(vga, gc) + 6,
      .swidth = 1, .wmask = 0xFF, .fields = gcmisc_fields, .nfields = 3 },
    FILE_REG("COLOR_DONT_CARE", gc, 7, 0, 0xFF),
    FILE_REG("BIT_MASK", gc, 8, 0xFF, 0xFF),
    FILE_REG("GR09", gc, 9, 0, 0), FILE_REG("GR0A", gc, 10, 0, 0),
    FILE_REG("GR0B", gc, 11, 0, 0), FILE_REG("GR0C", gc, 12, 0, 0),
    FILE_REG("GR0D", gc, 13, 0, 0), FILE_REG("GR0E", gc, 14, 0, 0),
    FILE_REG("GR0F", gc, 15, 0, 0),
};

static const uam_reg_table gc_table = {
    .name = "vga-graphics", .regs = gc_regs, .nregs = sizeof(gc_regs) / sizeof(gc_regs[0]),
};

#define CRTC_PROT(nm, i) \
    { .name = nm, .off = (i), .width = 1, .store = UAM_REG_INT, \
      .at = offsetof(vga, crtc) + (i), .swidth = 1, .wmask = 0xFF, .write = crtc_protected }

static const uam_field vsync_end_fields[] = { { "VSYNC_END", 0, 4 }, { "PROTECT", 7, 1 } };

/* The CRT controller (the whole index; past LINE_COMPARE nothing answers). */
static const uam_reg crtc_regs[] = {
    CRTC_PROT("HTOTAL", 0), CRTC_PROT("HDISP_END", 1), CRTC_PROT("HBLANK_START", 2),
    CRTC_PROT("HBLANK_END", 3), CRTC_PROT("HSYNC_START", 4), CRTC_PROT("HSYNC_END", 5),
    CRTC_PROT("VTOTAL", 6), CRTC_PROT("OVERFLOW", 7),
    FILE_REG("PRESET_ROW_SCAN", crtc, 8, 0, 0xFF),
    FILE_REG("MAX_SCAN_LINE", crtc, 9, 0, 0xFF),
    FILE_REG("CURSOR_START", crtc, 10, 0, 0xFF),
    FILE_REG("CURSOR_END", crtc, 11, 0, 0xFF),
    FILE_REG("START_ADDR_HI", crtc, 12, 0, 0xFF),
    FILE_REG("START_ADDR_LO", crtc, 13, 0, 0xFF),
    FILE_REG("CURSOR_LOC_HI", crtc, 14, 0, 0xFF),
    FILE_REG("CURSOR_LOC_LO", crtc, 15, 0, 0xFF),
    FILE_REG("VSYNC_START", crtc, 16, 0, 0xFF),
    { .name = "VSYNC_END", .off = 17, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(vga, crtc) + 17, .swidth = 1, .wmask = 0xFF, .fields = vsync_end_fields,
      .nfields = 2 },
    FILE_REG("VDISP_END", crtc, 18, 0, 0xFF),
    FILE_REG("OFFSET", crtc, 19, 0, 0xFF),
    FILE_REG("UNDERLINE_LOC", crtc, 20, 0, 0xFF),
    FILE_REG("VBLANK_START", crtc, 21, 0, 0xFF),
    FILE_REG("VBLANK_END", crtc, 22, 0, 0xFF),
    FILE_REG("MODE_CONTROL", crtc, 23, 0, 0xFF),
    FILE_REG("LINE_COMPARE", crtc, 24, 0, 0xFF),
};

static const uam_reg_table crtc_table = {
    .name = "vga-crtc", .regs = crtc_regs, .nregs = sizeof(crtc_regs) / sizeof(crtc_regs[0]),
};

/* The attribute controller as its data port reads it (index & 0x1F; the writes go
 * through the index port's flip-flop). Registers 0x15-0x1F read back, take no writes. */
static const uam_reg attr_regs[] = {
    { .name = "PALETTE", .off = 0, .width = 1, .count = 16, .stride = 1,
      UAM_REG_ARRAY_AT(vga, attr), .wmask = 0xFF },
    FILE_REG("MODE_CONTROL", attr, 0x10, 0, 0xFF),
    FILE_REG("OVERSCAN_COLOR", attr, 0x11, 0, 0xFF),
    FILE_REG("COLOR_PLANE_ENABLE", attr, 0x12, 0, 0xFF),
    FILE_REG("HPAN", attr, 0x13, 0, 0xFF),
    FILE_REG("COLOR_SELECT", attr, 0x14, 0, 0xFF),
    FILE_REG("AR15", attr, 0x15, 0, 0), FILE_REG("AR16", attr, 0x16, 0, 0),
    FILE_REG("AR17", attr, 0x17, 0, 0), FILE_REG("AR18", attr, 0x18, 0, 0),
    FILE_REG("AR19", attr, 0x19, 0, 0), FILE_REG("AR1A", attr, 0x1A, 0, 0),
    FILE_REG("AR1B", attr, 0x1B, 0, 0), FILE_REG("AR1C", attr, 0x1C, 0, 0),
    FILE_REG("AR1D", attr, 0x1D, 0, 0), FILE_REG("AR1E", attr, 0x1E, 0, 0),
    FILE_REG("AR1F", attr, 0x1F, 0, 0),
};

static const uam_reg_table attr_table = {
    .name = "vga-attribute", .regs = attr_regs, .nregs = sizeof(attr_regs) / sizeof(attr_regs[0]),
};

static const uam_field misc_fields[] = {
    { "IOAS", 0, 1 }, { "ERAM", 1, 1 }, { "CS", 2, 2 }, { "OE_PAGE", 5, 1 }, { "HSYNCP", 6, 1 },
    { "VSYNCP", 7, 1 },
};
static const uam_field status0_fields[] = { { "SS", 4, 1 } };
static const uam_field status1_fields[] = { { "DD", 0, 1 }, { "VRETRACE", 3, 1 } };
static const uam_field attr_index_fields[] = { { "INDEX", 0, 5 }, { "PAS", 5, 1 } };

#define P(port) ((port) - 0x3B0)
/* The CRT controller's ports and input status 1 at base (0x3B4 or 0x3D4), answering while
 * MISC_OUTPUT's IOAS is io (0: monochrome, 1: colour). */
#define CRTC_SET(base, io) \
    { .name = "CRTC_INDEX", .off = P(base), .width = 1, UAM_REG_AT(vga, crtc_idx), \
      .wmask = 0xFF, .flags = UAM_REG_COND, UAM_REG_COND_AT(vga, misc, 1, io) }, \
    { .name = "CRTC_DATA", .off = P(base) + 1, .width = 1, .window = &crtc_table, \
      UAM_REG_INDEX_AT(vga, crtc_idx, 0xFF), .flags = UAM_REG_COND | UAM_REG_WINDOW, \
      UAM_REG_COND_AT(vga, misc, 1, io) }, \
    { .name = "INPUT_STATUS_1", .off = P(base) + 6, .width = 1, .read = status1_read, \
      .peek = status1_peek, .fields = status1_fields, .nfields = 2, \
      .flags = UAM_REG_COND | UAM_REG_RD, UAM_REG_COND_AT(vga, misc, 1, io) }, \
    { .name = "FEATURE_CONTROL", .off = P(base) + 6, .width = 1, UAM_REG_AT(vga, feature), \
      .wmask = 0xFF, .flags = UAM_REG_COND | UAM_REG_WR, UAM_REG_COND_AT(vga, misc, 1, io) }

/* Offsets are port - 0x3B0. The CRT controller and input status 1 answer at 0x3Bx or
 * 0x3Dx as MISC_OUTPUT's IOAS selects. Reset: every register 0 but the sequencer's map
 * mask (0x0F) and memory mode (planar, 0x04), the bit mask (0xFF) and the DAC mask
 * (0xFF); the palette, the DAC's colours and display memory are kept (vga_reset_hook
 * clears the hidden state). */
static const uam_reg io_regs[] = {
    CRTC_SET(0x3B4, 0),
    { .name = "ATTR_INDEX", .off = P(0x3C0), .width = 1, UAM_REG_AT(vga, attr_idx),
      .flags = UAM_REG_RD, .fields = attr_index_fields, .nfields = 2 },
    { .name = "ATTR_INDEX_DATA", .off = P(0x3C0), .width = 1, .flags = UAM_REG_WR,
      .write = attr_write },
    { .name = "ATTR_DATA", .off = P(0x3C1), .width = 1, .flags = UAM_REG_RD | UAM_REG_WINDOW,
      .window = &attr_table, UAM_REG_INDEX_AT(vga, attr_idx, 0x1F) },
    { .name = "INPUT_STATUS_0", .off = P(0x3C2), .width = 1, .reset = 0x10,
      .flags = UAM_REG_RD, .fields = status0_fields, .nfields = 1 },
    { .name = "MISC_OUTPUT", .off = P(0x3C2), .width = 1, UAM_REG_AT(vga, misc), .wmask = 0xFF,
      .flags = UAM_REG_WR, .fields = misc_fields, .nfields = 6 },
    { .name = "VIDEO_ENABLE", .off = P(0x3C3), .width = 1, UAM_REG_AT(vga, vss), .wmask = 0xFF },
    { .name = "SEQ_INDEX", .off = P(0x3C4), .width = 1, UAM_REG_AT(vga, seq_idx), .wmask = 0xFF },
    { .name = "SEQ_DATA", .off = P(0x3C5), .width = 1, .flags = UAM_REG_WINDOW,
      .window = &seq_table, UAM_REG_INDEX_AT(vga, seq_idx, 7) },
    { .name = "DAC_MASK", .off = P(0x3C6), .width = 1, UAM_REG_AT(vga, dac_mask), .reset = 0xFF,
      .wmask = 0xFF },
    { .name = "DAC_STATE", .off = P(0x3C7), .width = 1, UAM_REG_AT(vga, dac_state),
      .flags = UAM_REG_RD },
    { .name = "DAC_READ_INDEX", .off = P(0x3C7), .width = 1, UAM_REG_AT(vga, dac_rd),
      .wmask = 0xFF, .flags = UAM_REG_WR, .write = dac_index_written },
    { .name = "DAC_WRITE_INDEX", .off = P(0x3C8), .width = 1, UAM_REG_AT(vga, dac_wr),
      .wmask = 0xFF, .write = dac_index_written },
    { .name = "DAC_DATA", .off = P(0x3C9), .width = 1, .read = dac_data_read,
      .peek = dac_data_peek, .write = dac_data_write },
    { .name = "FEATURE_CONTROL", .off = P(0x3CA), .width = 1, UAM_REG_AT(vga, feature),
      .flags = UAM_REG_RD },
    { .name = "MISC_OUTPUT", .off = P(0x3CC), .width = 1, UAM_REG_AT(vga, misc),
      .flags = UAM_REG_RD, .fields = misc_fields, .nfields = 6 },
    { .name = "GC_INDEX", .off = P(0x3CE), .width = 1, UAM_REG_AT(vga, gc_idx), .wmask = 0xFF },
    { .name = "GC_DATA", .off = P(0x3CF), .width = 1, .flags = UAM_REG_WINDOW,
      .window = &gc_table, UAM_REG_INDEX_AT(vga, gc_idx, 15) },
    CRTC_SET(0x3D4, 1),
};

static void vga_reset_hook(uam_reg_device *rd, uam_reset_kind kind);

static const uam_reg_table io_table = {
    .name = "vga", .regs = io_regs, .nregs = sizeof(io_regs) / sizeof(io_regs[0]),
    .unlisted = UAM_REGS_OTHER, .other_read = ff_read, .other_write = ignore_write,
    .reset = vga_reset_hook,
};

#undef P
#undef CRTC_SET
#undef CRTC_PROT
#undef FILE_REG

/* After the table's values: the CRT controller's bytes past its registers, the
 * flip-flop, the DAC's component, the latches and the status pattern. */
static void vga_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    vga *v = of_rd(rd);
    memset(v->crtc + 0x19, 0, sizeof(v->crtc) - 0x19);
    v->attr_ff = false;
    v->dac_sub = 0;
    memset(v->latch, 0, sizeof(v->latch));
    v->status_reads = 0;
}

/* ---- lifecycle ------------------------------------------------------------------ */

static void vga_destroy(uam_brick *brick)
{
    vga *v = from_io(uam_device_of(brick));
    uam_pci_func_fini(&v->fn);
}

static void vga_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    vga *v = from_io(d);
    const uint8_t b[] = { v->misc, v->vss, v->feature, v->seq_idx, v->crtc_idx, v->gc_idx,
                          v->attr_idx, v->attr_ff, v->dac_mask, v->dac_state, v->dac_rd,
                          v->dac_wr, v->dac_sub };
    uam_state_put_bytes(w, b, sizeof(b));
    uam_state_put_bytes(w, v->seq, sizeof(v->seq));
    uam_state_put_bytes(w, v->crtc, sizeof(v->crtc));
    uam_state_put_bytes(w, v->gc, sizeof(v->gc));
    uam_state_put_bytes(w, v->attr, sizeof(v->attr));
    uam_state_put_bytes(w, &v->dac[0][0], sizeof(v->dac));
    uam_state_put_bytes(w, v->latch, sizeof(v->latch));
    uam_state_put_u32(w, v->status_reads);
    uam_state_put_bytes(w, v->vram, sizeof(v->vram));
}

static void vga_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    vga *v = from_io(d);
    uint8_t b[13];
    uam_state_get_bytes(r, b, sizeof(b));
    v->misc = b[0]; v->vss = b[1]; v->feature = b[2]; v->seq_idx = b[3]; v->crtc_idx = b[4];
    v->gc_idx = b[5]; v->attr_idx = b[6]; v->attr_ff = b[7]; v->dac_mask = b[8];
    v->dac_state = b[9]; v->dac_rd = b[10]; v->dac_wr = b[11]; v->dac_sub = b[12] % 3;
    uam_state_get_bytes(r, v->seq, sizeof(v->seq));
    uam_state_get_bytes(r, v->crtc, sizeof(v->crtc));
    uam_state_get_bytes(r, v->gc, sizeof(v->gc));
    uam_state_get_bytes(r, v->attr, sizeof(v->attr));
    uam_state_get_bytes(r, &v->dac[0][0], sizeof(v->dac));
    uam_state_get_bytes(r, v->latch, sizeof(v->latch));
    v->status_reads = uam_state_get_u32(r);
    uam_state_get_bytes(r, v->vram, sizeof(v->vram));
}

static const uam_device_ops io_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "vga", .reset = uam_regs_reset,
               .save = vga_save, .restore = vga_restore, .destroy = vga_destroy,
               .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = io_read, .write = io_write, .peek = io_peek,
    .regs = uam_regs_view,
};
static const uam_device_ops mem_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "vga-memory", .flags = UAM_BRICK_STATELESS },
    .read = mem_read, .write = mem_write, .peek = mem_peek,
};

uam_device *uam_vga_create(uam_machine *m, const char *name, uint16_t vendor, uint16_t device,
                           uint8_t revision)
{
    vga *v = uam_reg_device_new(m, name, sizeof(*v), &io_ops, &io_table);
    if (!v)
        return NULL;
    const char *nm = uam_brick_name(&v->io.dev.brick);
    uam_device_init(&v->mem, &mem_ops, nm);
    uam_pci_func_init(&v->fn, nm, vendor, device, 0x03000000u | revision, NULL, v);
    return &v->io.dev;
}

uam_device   *uam_vga_io(uam_device *d)   { return d; }
uam_device   *uam_vga_mem(uam_device *d)  { return &from_io(d)->mem; }
uam_pci_func *uam_vga_func(uam_device *d) { return &from_io(d)->fn; }
