/*
 * view.h - A hart's view for devices (uam_hart_offer_dma_map, uam/dma_map.h) held against the
 * hart's own accesses: what test_dma_view.c needs of an ISA, one file each beside this one.
 *
 * The machine is one hart and VIEW_RAM bytes of RAM at 0 (and what `prepare` adds). Its RAM
 * from VIEW_DATA on holds words that say their own place, so what a load brings back says
 * where it went. Below are the code (VIEW_CODE: the access and a jump back to it) and
 * the ISA's tables (from VIEW_TABLES).
 */
#ifndef VIEW_H
#define VIEW_H

#include "../test_machine.h"
#include "uam/dma_map.h"

#define VIEW_CODE   0x1000u
#define VIEW_TABLES 0x100000u
#define VIEW_DATA   0x400000u
#define VIEW_RAM    0x2000000u

typedef struct view_isa {
    const char    *name;
    const uam_isa *isa;
    unsigned       privs[4], n_privs;      /* what its views are offered at */
    bool           kept;                   /* its caches are kept (uam_hart_set_caches) */
    void (*prepare)(uam_machine *m);       /* before sealing: the model, further memory */
    void (*setup)(uam_cpu *cpu, const struct view_isa *v);   /* once sealed: what stands for good */
    void (*shuffle)(uam_cpu *cpu);         /* other translations, and the hart told of them */
    void (*edit)(uam_cpu *cpu);            /* others, and it is not told; NULL: it always sees */
    uint64_t (*pick)(void);                /* an address to ask for, a multiple of 4 */
    /* The hart about to make the access at `priv` with its register for `value`; the mode it
     * is in otherwise: the other privilege, or a handler's. */
    void (*enter)(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value);
    void (*elsewhere)(uam_cpu *cpu, unsigned priv);
    uint32_t (*loaded)(uam_cpu *cpu);
} view_isa;

/* The word RAM holds at pa, as the hart reads it. */
static inline uint32_t view_word(uint64_t pa) { return (uint32_t)pa ^ 0xA5000000u; }

uint32_t view_rnd(uint32_t n);             /* 0 .. n - 1 */
static inline bool view_chance(unsigned in) { return view_rnd(in) == 0; }
/* A place in the data for a page of 2^shift bytes, aligned to it. */
static inline uint32_t view_frame(unsigned shift)
{
    const uint32_t size = UINT32_C(1) << shift, first = (VIEW_DATA + size - 1) >> shift;
    return (first + view_rnd((VIEW_RAM >> shift) - first)) << shift;
}
void view_put(uam_cpu *cpu, uint64_t pa, unsigned size, uint64_t v);   /* in the hart's order */
uint64_t view_get(uam_cpu *cpu, uint64_t pa, unsigned size);

extern const view_isa view_arm, view_mips, view_mips_kept, view_mips_fixed, view_ppc, view_ppc_kept,
    view_ppc_booke, view_ppc64, view_x86_32, view_x86_pae, view_x86_64, view_x86_64_kept, view_avr32a,
    view_avr32b, view_xtensa;

#endif /* VIEW_H */
