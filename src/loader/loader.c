/*
 * loader.c - ELF and raw image loaders (uam/loader.h).
 *
 * ELF segments are loaded at their physical address (p_paddr), which is
 * what firmware linker scripts use for load-time placement.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/isa.h"
#include "uam/loader.h"
#include "uam/machine_core.h"

static uam_status read_file(const char *path, uint8_t **data, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        uam_log(UAM_LOG_ERROR, "loader", "cannot open %s", path);
        return UAM_ERR_INVALID;
    }
    uam_status st = UAM_OK;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return UAM_ERR_INVALID;
    }
    long sz = ftell(f);
    rewind(f);
    *data = malloc(sz > 0 ? (size_t)sz : 1);
    if (sz < 0 || !*data) {
        st = UAM_ERR_NOMEM;
    } else if (fread(*data, 1, (size_t)sz, f) != (size_t)sz) {
        st = UAM_ERR_INVALID;
    }
    fclose(f);
    if (st != UAM_OK) {
        free(*data);
        *data = NULL;
        return st;
    }
    *len = (size_t)sz;
    return UAM_OK;
}

/* Endian-aware field readers for ELF headers. */
static uint64_t rd(const uint8_t *p, unsigned size, bool be)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint64_t)p[be ? size - 1 - i : i] << (8 * i);
    return v;
}

#define PT_LOAD 1

/* ---- 64-bit PowerPC function symbols ----------------------------------------
 * A function's symbol does not name the instruction every call of it runs. In the first
 * version of the 64-bit ELF ABI it names a descriptor in the section .opd, whose first
 * doubleword is the code's address (and so does e_entry, when a function is the entry
 * point). In the second it names the global entry point, where a caller in another module
 * or through a pointer goes to have r2 set; a call within the module goes to the local
 * entry point after it, whose distance the symbol's st_other gives, and the global one
 * runs into it. */
#define EM_PPC64      21
#define ELF64_SHDR    64u

/* The code address in the descriptor at *addr, when section `ndx` (0: whichever holds
 * *addr) is a .opd of the image: true, *addr replaced. */
static bool ppc64_opd(const uint8_t *d, size_t len, bool be, unsigned ndx, uint64_t *addr)
{
    const uint64_t shoff = rd(d + 40, 8, be);
    const unsigned entsize = (unsigned)rd(d + 58, 2, be), n = (unsigned)rd(d + 60, 2, be),
                   strndx = (unsigned)rd(d + 62, 2, be);
    if (entsize < ELF64_SHDR || strndx >= n || shoff > len || (uint64_t)n * entsize > len - shoff)
        return false;
    const uint8_t *str = d + shoff + (uint64_t)strndx * entsize;
    const uint64_t stroff = rd(str + 24, 8, be), strsz = rd(str + 32, 8, be);
    if (stroff > len || strsz > len - stroff)
        return false;
    for (unsigned i = ndx ? ndx : 1; i < (ndx && ndx < n ? ndx + 1 : n); i++) {
        const uint8_t *sh = d + shoff + (uint64_t)i * entsize;
        const uint64_t nm = rd(sh, 4, be), at = rd(sh + 16, 8, be), off = rd(sh + 24, 8, be),
                       sz = rd(sh + 32, 8, be);
        if (nm >= strsz || strsz - nm < 5 || memcmp(d + stroff + nm, ".opd", 5))
            continue;
        if (off > len || sz > len - off || *addr < at || sz < 8 || *addr - at > sz - 8)
            continue;
        *addr = rd(d + off + (*addr - at), 8, be);
        return true;
    }
    return false;
}

static bool is_ppc64(const uint8_t *d, bool be) { return d[4] == 2 && rd(d + 18, 2, be) == EM_PPC64; }

/* How far the local entry point of a function symbol lies after its value (st_other's three
 * high bits: 2 to 6 are 4 to 64 bytes). */
static uint64_t ppc64_local_entry(const uint8_t *d, bool be, uint8_t other)
{
    const unsigned k = other >> 5;
    return (rd(d + 48, 4, be) & 3) == 2 && k >= 2 && k <= 6 ? UINT64_C(1) << k : 0;
}

/*
 * Translate a guest load address to physical through the ISA, if any. An address the
 * reset state cannot translate is taken as physical: a processor whose MMU is always
 * on (Book E) maps little more than its boot page at reset, and an ELF segment's load
 * address is a physical address.
 */
static uam_status load_bytes_xlated(uam_bus *bus, uam_cpu *cpu, uint64_t vaddr,
                                    const void *data, size_t len)
{
    if (!bus)
        return UAM_OK;             /* reading the headers only */
    if (!cpu || !cpu->isa || !cpu->isa->translate)
        return uam_bus_load_bytes(bus, vaddr, data, len);
    /* Translate per page, since a segment could in principle cross a mapping
     * boundary; load addresses here are page-aligned region starts in practice. */
    const uint8_t *p = data;
    while (len) {
        uam_xlate xl = { 0 };
        uint64_t pa = vaddr;
        if (cpu->isa->translate(cpu, vaddr, UAM_XLATE_DEBUG, &xl) == UAM_OK)
            pa = xl.paddr;
        else
            uam_log(UAM_LOG_DEBUG, "loader", "load address 0x%llx has no translation: physical",
                    (unsigned long long)vaddr);
        uint64_t page_end = (vaddr | (UAM_PAGE_SIZE - 1)) + 1;
        size_t chunk = (size_t)(page_end - vaddr);
        if (chunk > len)
            chunk = len;
        uam_status st = uam_bus_load_bytes(bus, pa, p, chunk);
        if (st != UAM_OK)
            return st;
        vaddr += chunk;
        p += chunk;
        len -= chunk;
    }
    return UAM_OK;
}

static uam_status load_elf_buf(uam_bus *bus, uam_cpu *cpu, const uint8_t *d, size_t len,
                               uam_image_info *info)
{
    if (len < 52 || memcmp(d, "\177ELF", 4) != 0)
        return UAM_ERR_INVALID;
    const bool is64 = d[4] == 2;
    const bool be = d[5] == 2;
    if ((d[4] != 1 && d[4] != 2) || (d[5] != 1 && d[5] != 2) || (is64 && len < 64))
        return UAM_ERR_INVALID;

    uint64_t entry = is64 ? rd(d + 24, 8, be) : rd(d + 24, 4, be);
    uint64_t phoff = is64 ? rd(d + 32, 8, be) : rd(d + 28, 4, be);
    unsigned phentsize = (unsigned)rd(d + (is64 ? 54 : 42), 2, be);
    unsigned phnum = (unsigned)rd(d + (is64 ? 56 : 44), 2, be);

    if (is_ppc64(d, be))
        ppc64_opd(d, len, be, 0, &entry);

    memset(info, 0, sizeof(*info));
    info->entry = entry;
    info->elf_machine = (uint16_t)rd(d + 18, 2, be);
    info->elf_class = is64 ? 64 : 32;

    for (unsigned i = 0; i < phnum; i++) {
        /* every bound as a subtraction: the fields are the file's, and 64 bits wide */
        if (phoff > len)
            return UAM_ERR_INVALID;
        uint64_t o = phoff + (uint64_t)i * phentsize;
        if (o > len || len - o < (is64 ? 56u : 32u))
            return UAM_ERR_INVALID;
        const uint8_t *ph = d + o;
        uint32_t type = (uint32_t)rd(ph, 4, be);
        uint64_t off, vaddr, paddr, filesz, memsz;
        if (is64) {
            off = rd(ph + 8, 8, be);  vaddr = rd(ph + 16, 8, be);  paddr = rd(ph + 24, 8, be);
            filesz = rd(ph + 32, 8, be); memsz = rd(ph + 40, 8, be);
        } else {
            off = rd(ph + 4, 4, be);  vaddr = rd(ph + 8, 4, be);  paddr = rd(ph + 12, 4, be);
            filesz = rd(ph + 16, 4, be); memsz = rd(ph + 20, 4, be);
        }
        if (type != PT_LOAD || memsz == 0)
            continue;
        if (off > len || filesz > len - off || filesz > memsz)
            return UAM_ERR_INVALID;
        uam_status st = UAM_OK;
        if (filesz)
            st = load_bytes_xlated(bus, cpu, paddr, d + off, (size_t)filesz);
        if (st == UAM_OK && memsz > filesz) {
            uint8_t *zero = calloc(1, (size_t)(memsz - filesz));
            if (!zero)
                return UAM_ERR_NOMEM;
            st = load_bytes_xlated(bus, cpu, paddr + filesz, zero, (size_t)(memsz - filesz));
            free(zero);
        }
        if (st != UAM_OK)
            return st;
        if (bus)
            uam_log(UAM_LOG_INFO, "loader", "segment %u: 0x%llx (%llu bytes)", i,
                (unsigned long long)paddr, (unsigned long long)memsz);
        if (!info->n_segments || vaddr < info->link_base)
            info->link_base = vaddr;
        info->n_segments++;
    }
    return info->n_segments ? UAM_OK : UAM_ERR_INVALID;
}

/* Whether a load may translate through `hart` (NULL: none, physical): only once its
 * machine has been reset, so that the translation is the reset state's and not whatever
 * the processor was created with. Refused with an error line. */
static bool hart_ready(uam_hart *hart)
{
    if (!hart || hart->brick.machine->was_reset)
        return true;
    uam_log(UAM_LOG_ERROR, "loader", "%s has not been reset: load through it after sealing, or "
            "with uam_machine_add_image", hart->name);
    return false;
}

/* The processor whose translation places an image (NULL: none). */
static uam_cpu *xlate_cpu(uam_hart *hart) { return hart ? uam_hart_cpu(hart) : NULL; }

uam_status uam_load_elf(uam_space *space, uam_hart *hart, const char *path, uam_image_info *info)
{
    if (!hart_ready(hart))
        return UAM_ERR_INVALID;
    uint8_t *d;
    size_t len;
    uam_status st = read_file(path, &d, &len);
    if (st != UAM_OK)
        return st;
    st = load_elf_buf(uam_space_bus(space), xlate_cpu(hart), d, len, info);
    free(d);
    return st;
}

uam_status uam_load_raw(uam_space *space, uam_hart *hart, const char *path, uint64_t base,
                        uam_image_info *info)
{
    if (!hart_ready(hart))
        return UAM_ERR_INVALID;
    uint8_t *d;
    size_t len;
    uam_status st = read_file(path, &d, &len);
    if (st != UAM_OK)
        return st;
    st = load_bytes_xlated(uam_space_bus(space), xlate_cpu(hart), base, d, len);
    free(d);
    memset(info, 0, sizeof(*info));
    info->entry = base;
    info->link_base = base;
    info->n_segments = 1;
    return st;
}

uam_status uam_load_image(uam_space *space, uam_hart *hart, const char *path, uint64_t raw_base,
                          uam_image_info *info)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        uam_log(UAM_LOG_ERROR, "loader", "cannot open %s", path);
        return UAM_ERR_INVALID;
    }
    unsigned char magic[4] = { 0 };
    size_t n = fread(magic, 1, 4, f);
    fclose(f);
    if (n == 4 && memcmp(magic, "\177ELF", 4) == 0)
        return uam_load_elf(space, hart, path, info);
    return uam_load_raw(space, hart, path, raw_base, info);
}

uam_status uam_machine_add_image(uam_machine *m, uam_hart *hart, const char *path,
                                 uint64_t raw_base, uam_image_info *info)
{
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "loader", "%s: images are added before sealing", path);
        return UAM_ERR_SEALED;
    }
    if (hart && hart->brick.machine != m) {
        uam_log(UAM_LOG_ERROR, "loader", "%s: %s is not a hart of machine '%s'", path,
                hart->name, m->name);
        return UAM_ERR_INVALID;
    }
    uint8_t *d;
    size_t len;
    uam_status st = read_file(path, &d, &len);
    if (st != UAM_OK)
        return st;
    if (len >= 4 && memcmp(d, "\177ELF", 4) == 0) {
        st = load_elf_buf(NULL, NULL, d, len, info);
    } else {
        memset(info, 0, sizeof(*info));
        info->entry = raw_base;
        info->link_base = raw_base;
        info->n_segments = 1;
    }
    free(d);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "loader", "%s: not an image the loader places", path);
        return st;
    }
    uam_machine_image *grown = realloc(m->images, (m->n_images + 1) * sizeof(*grown));
    char *copy = strdup(path);
    if (grown)
        m->images = grown;
    if (!grown || !copy) {
        free(copy);
        return UAM_ERR_NOMEM;
    }
    m->images[m->n_images++] = (uam_machine_image){ .path = copy, .hart = hart, .raw_base = raw_base };
    return UAM_OK;
}

void uam_machine_load_images(uam_machine *m)
{
    for (uint32_t i = 0; i < m->n_images; i++) {
        const uam_machine_image *im = &m->images[i];
        uam_image_info info;
        /* Into the space of the hart whose view translates it (the first, physical). */
        uam_space *sp = im->hart ? uam_hart_space(im->hart) : uam_machine_space(m);
        uam_status st = uam_load_image(sp, im->hart, im->path, im->raw_base, &info);
        if (st != UAM_OK)
            uam_log(UAM_LOG_ERROR, "loader", "cannot place %s after the reset: %s", im->path,
                    uam_status_str(st));
    }
}

#define SHT_SYMTAB 2
#define SHT_DYNSYM 11

/* The symbol `name` in the symbol table of type `want`: 1 found, 0 not there, -1 bad file.
 * `whole`: a function from its first instruction, else from the one every call runs. */
static int find_symbol(const uint8_t *d, size_t len, bool is64, bool be, uint32_t want,
                       const char *name, bool whole, uint64_t *value, uint64_t *size)
{
    const uint64_t shoff = is64 ? rd(d + 40, 8, be) : rd(d + 32, 4, be);
    const unsigned shentsize = (unsigned)rd(d + (is64 ? 58 : 46), 2, be);
    const unsigned shnum = (unsigned)rd(d + (is64 ? 60 : 48), 2, be);
    const unsigned need = is64 ? 64 : 40;
    if (!shnum)
        return 0;
    if (shoff > len || shentsize < need || (uint64_t)shnum * shentsize > len - shoff)
        return -1;
    const size_t nlen = strlen(name);
    for (unsigned i = 0; i < shnum; i++) {
        const uint8_t *sh = d + shoff + (uint64_t)i * shentsize;
        if ((uint32_t)rd(sh + 4, 4, be) != want)
            continue;
        uint64_t off = is64 ? rd(sh + 24, 8, be) : rd(sh + 16, 4, be);
        uint64_t sz = is64 ? rd(sh + 32, 8, be) : rd(sh + 20, 4, be);
        uint32_t link = (uint32_t)rd(sh + (is64 ? 40 : 24), 4, be);
        uint64_t ent = is64 ? rd(sh + 56, 8, be) : rd(sh + 36, 4, be);
        if (link >= shnum || ent < (is64 ? 24u : 16u) || off > len || sz > len - off)
            return -1;
        const uint8_t *st = d + shoff + (uint64_t)link * shentsize;
        uint64_t stroff = is64 ? rd(st + 24, 8, be) : rd(st + 16, 4, be);
        uint64_t strsz = is64 ? rd(st + 32, 8, be) : rd(st + 20, 4, be);
        if (stroff > len || strsz > len - stroff)
            return -1;
        for (uint64_t k = 0; k + ent <= sz; k += ent) {
            const uint8_t *sym = d + off + k;
            uint32_t nm = (uint32_t)rd(sym, 4, be);
            uint16_t shndx = (uint16_t)rd(sym + (is64 ? 6 : 14), 2, be);
            if (!shndx || nm >= strsz || strsz - nm <= nlen)
                continue;   /* undefined, or the name does not fit */
            const char *s = (const char *)d + stroff + nm;
            if (memcmp(s, name, nlen) || s[nlen])
                continue;
            *value = is64 ? rd(sym + 8, 8, be) : rd(sym + 4, 4, be);
            *size = is64 ? rd(sym + 16, 8, be) : rd(sym + 8, 4, be);
            if (is_ppc64(d, be) && (sym[4] & 0xF) == 2 && !ppc64_opd(d, len, be, shndx, value) && !whole) {
                const uint64_t past = ppc64_local_entry(d, be, sym[5]);
                *value += past;
                *size -= past < *size ? past : *size;
            }
            return 1;
        }
    }
    return 0;
}

static uam_status elf_symbol(const char *path, const char *name, bool whole, uint64_t *value,
                             uint64_t *size, const char **why)
{
    const char *w = NULL;
    uint8_t *d;
    size_t len;
    uam_status st = read_file(path, &d, &len);
    if (st != UAM_OK) {
        if (why)
            *why = "cannot read the image";
        return st;
    }
    if (len < 64 || memcmp(d, "\177ELF", 4) || (d[4] != 1 && d[4] != 2) || (d[5] != 1 && d[5] != 2)) {
        w = "the image is no ELF file";
    } else {
        const bool is64 = d[4] == 2, be = d[5] == 2;
        int r = find_symbol(d, len, is64, be, SHT_SYMTAB, name, whole, value, size);
        if (r == 0)
            r = find_symbol(d, len, is64, be, SHT_DYNSYM, name, whole, value, size);
        if (r < 0)
            w = "the ELF section headers are corrupt";
        else if (r == 0)
            w = "no such symbol in the image";
    }
    free(d);
    if (why)
        *why = w;
    return w ? UAM_ERR_INVALID : UAM_OK;
}

uam_status uam_elf_symbol(const char *path, const char *name, uint64_t *value, uint64_t *size,
                          const char **why)
{
    return elf_symbol(path, name, false, value, size, why);
}

uam_status uam_elf_symbol_extent(const char *path, const char *name, uint64_t *start,
                                 uint64_t *size, const char **why)
{
    return elf_symbol(path, name, true, start, size, why);
}

/* ---- symbols for naming addresses ---------------------------------------- */

typedef struct sym_ent {
    uint64_t addr, size;
    uint32_t name;   /* offset into names */
} sym_ent;

struct uam_symtab {
    sym_ent *e;
    size_t   n;
    char    *names;
};

static int sym_cmp(const void *x, const void *y)
{
    const sym_ent *a = x, *b = y;
    return a->addr < b->addr ? -1 : a->addr > b->addr;
}

/* Collect the function symbols of the table of type `want` into t. false: bad file or
 * out of memory. */
static bool collect_symbols(uam_symtab *t, const uint8_t *d, size_t len, bool is64, bool be,
                            uint32_t want, bool arm)
{
    const uint64_t shoff = is64 ? rd(d + 40, 8, be) : rd(d + 32, 4, be);
    const unsigned shentsize = (unsigned)rd(d + (is64 ? 58 : 46), 2, be);
    const unsigned shnum = (unsigned)rd(d + (is64 ? 60 : 48), 2, be);
    if (!shnum)
        return true;
    if (shoff > len || shentsize < (is64 ? 64u : 40u) || (uint64_t)shnum * shentsize > len - shoff)
        return false;
    for (unsigned i = 0; i < shnum; i++) {
        const uint8_t *sh = d + shoff + (uint64_t)i * shentsize;
        if ((uint32_t)rd(sh + 4, 4, be) != want)
            continue;
        uint64_t off = is64 ? rd(sh + 24, 8, be) : rd(sh + 16, 4, be);
        uint64_t sz = is64 ? rd(sh + 32, 8, be) : rd(sh + 20, 4, be);
        uint32_t link = (uint32_t)rd(sh + (is64 ? 40 : 24), 4, be);
        uint64_t ent = is64 ? rd(sh + 56, 8, be) : rd(sh + 36, 4, be);
        if (link >= shnum || ent < (is64 ? 24u : 16u) || off > len || sz > len - off)
            return false;
        const uint8_t *st = d + shoff + (uint64_t)link * shentsize;
        uint64_t stroff = is64 ? rd(st + 24, 8, be) : rd(st + 16, 4, be);
        uint64_t strsz = is64 ? rd(st + 32, 8, be) : rd(st + 20, 4, be);
        if (stroff > len || strsz > len - stroff || !strsz || strsz > UINT32_MAX)
            return false;
        const size_t max = (size_t)(sz / ent);
        sym_ent *e = realloc(t->e, sizeof(*e) * (t->n + max + 1));
        char *names = malloc((size_t)strsz + 1);
        if (!e || !names) {
            free(names);
            if (e)
                t->e = e;
            return false;
        }
        t->e = e;
        memcpy(names, d + stroff, (size_t)strsz);
        names[strsz - 1] = '\0';
        names[strsz] = '\0';
        free(t->names);   /* one table's names are kept: .symtab's, else .dynsym's */
        t->names = names;
        t->n = 0;
        for (uint64_t k = 0; k + ent <= sz; k += ent) {
            const uint8_t *sym = d + off + k;
            const uint32_t nm = (uint32_t)rd(sym, 4, be);
            const uint8_t info = sym[is64 ? 4 : 12];
            const uint16_t shndx = (uint16_t)rd(sym + (is64 ? 6 : 14), 2, be);
            const unsigned type = info & 0xF;
            /* functions, and untyped labels (hand-written assembly) that are not ARM's
             * mapping symbols ($a, $t, $d) or local labels */
            if (!shndx || shndx >= 0xFF00 || nm >= strsz || !names[nm] || (type != 2 && type != 0)
                || names[nm] == '$' || (type == 0 && names[nm] == '.'))
                continue;
            uint64_t v = is64 ? rd(sym + 8, 8, be) : rd(sym + 4, 4, be);
            if (arm && type == 2)
                v &= ~UINT64_C(1);
            if (type == 2 && is_ppc64(d, be))
                ppc64_opd(d, len, be, shndx, &v);
            t->e[t->n++] = (sym_ent){ .addr = v, .size = is64 ? rd(sym + 16, 8, be) : rd(sym + 8, 4, be),
                                      .name = nm };
        }
        return true;
    }
    return true;
}

uam_symtab *uam_elf_symtab(const char *path)
{
    uint8_t *d;
    size_t len;
    if (read_file(path, &d, &len) != UAM_OK)
        return NULL;
    uam_symtab *t = NULL;
    if (len >= 64 && !memcmp(d, "\177ELF", 4) && (d[4] == 1 || d[4] == 2) && (d[5] == 1 || d[5] == 2)
        && (t = calloc(1, sizeof(*t)))) {
        const bool is64 = d[4] == 2, be = d[5] == 2;
        const bool arm = rd(d + 18, 2, be) == 40;
        bool ok = collect_symbols(t, d, len, is64, be, SHT_SYMTAB, arm);
        if (ok && !t->n)
            ok = collect_symbols(t, d, len, is64, be, SHT_DYNSYM, arm);
        if (!ok || !t->n) {
            uam_symtab_free(t);
            t = NULL;
        } else {
            qsort(t->e, t->n, sizeof(*t->e), sym_cmp);
        }
    }
    free(d);
    return t;
}

void uam_symtab_free(uam_symtab *t)
{
    if (!t)
        return;
    free(t->e);
    free(t->names);
    free(t);
}

bool uam_symtab_find(const uam_symtab *t, uint64_t addr, const char **name, uint64_t *off)
{
    size_t lo = 0, hi = t->n;   /* the last symbol with addr <= the address */
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (t->e[mid].addr <= addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return false;
    /* Among symbols at one address the sized one names the function. */
    size_t k = lo - 1;
    for (size_t i = k; t->e[i].addr == t->e[k].addr; i--) {
        if (t->e[i].size) {
            k = i;
            break;
        }
        if (!i)
            break;
    }
    const sym_ent *e = &t->e[k];
    if (e->size && addr - e->addr >= e->size)
        return false;
    *name = t->names + e->name;
    *off = addr - e->addr;
    return true;
}

uam_status uam_load_file(const char *path, uint8_t **data, size_t *len)
{
    return read_file(path, data, len);
}
