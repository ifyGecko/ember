/*
 * uam/loader.h - Firmware image loaders.
 *
 * Loaders place image bytes into a machine's address space and report the entry
 * point. They do not know about boards.
 *
 * Dependencies: space.h, brick.h.
 */
#ifndef UAM_LOADER_H
#define UAM_LOADER_H

#include "uam/brick.h"
#include "uam/space.h"

typedef struct uam_image_info {
    uint64_t entry;         /* virtual entry address (image's own address space); of a 64-bit
                             * PowerPC image whose entry is a function descriptor (.opd), the
                             * code's (its r2 is not set: start code does that) */
    uint16_t elf_machine;   /* EM_* for ELF images, 0 for raw */
    uint8_t  elf_class;     /* 32 or 64; 0 for raw */
    uint32_t n_segments;
    uint64_t link_base;     /* lowest virtual address of a loaded segment (ELF PT_LOAD
                             * p_vaddr; the base for a raw image): the image's link base */
} uam_image_info;

/*
 * Image load addresses (ELF segment addresses, the raw base) are in the
 * guest's own address space. When `hart` is non-NULL and its ISA defines a
 * translation, each load address is translated to a physical address before
 * the bytes are written to the space - so a MIPS image linked at kseg0/kseg1
 * lands in physical RAM. A NULL `hart` loads at the addresses as given.
 * `info->entry` is always the untranslated (virtual) entry. The translation is the reset
 * state's: a hart whose machine has not been reset yet (its world not sealed) is refused
 * (UAM_ERR_INVALID, an error line). A board that places an image while it builds uses
 * uam_machine_add_image.
 */
uam_status uam_load_elf(uam_space *space, uam_hart *hart, const char *path, uam_image_info *info);
uam_status uam_load_raw(uam_space *space, uam_hart *hart, const char *path, uint64_t base,
                        uam_image_info *info);
uam_status uam_load_image(uam_space *space, uam_hart *hart, const char *path, uint64_t raw_base,
                          uam_image_info *info);

/*
 * An image machine m places at every system reset, the first being sealing's: once its
 * harts are reset, into the space `hart` executes in (uam_hart_space; NULL: the machine's
 * first), as uam_load_image would through `hart` (NULL: physical), so that a
 * translation is always the reset state's; the harts are then reset again, so that what a
 * reset reads from memory (a 6502's vector) is the image's. Fills *info now from the image's
 * headers (as uam_load_image would; entry is raw_base for a raw image). Before sealing:
 * UAM_ERR_SEALED after it; UAM_ERR_INVALID for a file that cannot be read or parsed, or a
 * hart of another machine. Each refusal with an error line.
 */
uam_status uam_machine_add_image(uam_machine *m, uam_hart *hart, const char *path,
                                 uint64_t raw_base, uam_image_info *info);

/* Read a whole file into a malloc'd buffer the caller frees (for boards that
 * place images themselves, e.g. into a flash device). */
uam_status uam_load_file(const char *path, uint8_t **data, size_t *len);

/*
 * A symbol of an ELF file's symbol table (.symtab, else .dynsym): its value (the
 * address, as the image links it; an ARM Thumb function's has bit 0 set, as ember's pcs
 * do) and size. The first defined symbol of that name wins. UAM_ERR_INVALID: not an ELF
 * file, no symbol table, or no such symbol (*why says which, if given).
 *
 * A function of a 64-bit PowerPC image is given by the instruction every call of it runs,
 * with the size from there: the code its descriptor names (the first ELF ABI, .opd), the
 * local entry point (the second), 8 bytes or so after the symbol's value.
 * uam_elf_symbol_extent gives it from its first instruction, for a range of addresses: the
 * same but for that prologue.
 */
uam_status uam_elf_symbol(const char *path, const char *name, uint64_t *value, uint64_t *size,
                          const char **why);
uam_status uam_elf_symbol_extent(const char *path, const char *name, uint64_t *start,
                                 uint64_t *size, const char **why);

/*
 * The function symbols of an ELF file, for naming addresses (a backtrace). NULL: not an
 * ELF file, no symbol table, or out of memory. uam_symtab_find gives the symbol at or
 * before `addr` (inside it, when the symbol has a size) and how far into it addr is;
 * pass the address without ISA state bits (a Thumb symbol is stored without bit 0).
 */
typedef struct uam_symtab uam_symtab;
uam_symtab *uam_elf_symtab(const char *path);
void        uam_symtab_free(uam_symtab *t);
bool        uam_symtab_find(const uam_symtab *t, uint64_t addr, const char **name, uint64_t *off);

#endif /* UAM_LOADER_H */
