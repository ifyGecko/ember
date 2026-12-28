/*
 * mmu.h - Segments and a hashed page table for the 64-bit PowerPC images that run
 * translated: the table is 256 KiB (HTABSIZE 0) at HTAB, which no section uses. 4 KiB pages
 * (shift 12) and the reference identity's 16 MiB ones (24). A real address is its own
 * effective address in the segments mmu_identity makes, so that code goes on where it is
 * when translation is switched on, and interrupt handlers, which run untranslated, see the
 * same addresses.
 */
#ifndef PPC64_MMU_H
#define PPC64_MMU_H

#include <stdint.h>

#define HTAB 0x800000ul

enum { SLB_KS = 0x800, SLB_KP = 0x400, SLB_N = 0x200, SLB_L = 0x100, SLB_C = 0x80 };
enum { PTE_R = 0x100, PTE_C = 0x80, PTE_IG = 0x28, PTE_N = 4, PTE_RW = 2, PTE_RO = 3 };

static inline void slbmte(unsigned index, uint64_t ea, uint64_t vsid, unsigned bits)
{
    __asm__ volatile("slbmte %0,%1; isync" :: "r"(vsid << 12 | bits), "r"(ea >> 28 << 28 | 0x8000000ul | index) : "memory");
}
static inline void slbie(uint64_t ea)
{
    __asm__ volatile("isync; slbie %0; isync" :: "r"(ea >> 28 << 28) : "memory");
}

/* The entry of a page: the free one the search comes to first. Its real address. */
static volatile uint64_t *mmu_map(uint64_t vsid, uint64_t ea, uint64_t pa, unsigned shift, unsigned low)
{
    uint64_t hash = (vsid & 0x7FFFFFFFFFul) ^ ((ea & 0xFFFFFFFul) >> shift);
    const uint64_t avpn = (vsid << 12 | (ea >> 23 & 31) << 7) & ~(shift > 23 ? (1ul << (shift - 16)) - 1 : 0);
    for (uint64_t h = 0; h < 4; h += 2, hash = ~hash) {
        volatile uint64_t *p = (volatile uint64_t *)(HTAB + (hash & 0x7FF) * 128);
        for (unsigned k = 0; k < 8; k++, p += 2)
            if (!(p[0] & 1)) {
                p[1] = pa >> shift << shift | low;
                __asm__ volatile("eieio" ::: "memory");
                p[0] = avpn | (shift > 12 ? 4 : 0) | h | 1;
                __asm__ volatile("ptesync" ::: "memory");
                return p;
            }
    }
    return 0;
}

/* The page out of the table and of every processor's translations. */
static inline void mmu_unmap(volatile uint64_t *pte, uint64_t vsid, uint64_t ea)
{
    pte[0] = 0;
    __asm__ volatile("ptesync; tlbie %0; eieio; tlbsync; ptesync" :: "r"((vsid << 28 | (ea & 0xFFFFFFFul)) & ~0xFFFul) : "memory");
}

/* An empty table, and in it the image's RAM, the devices and the high RAM at their real
 * addresses: segments 0, 15 and 16 with these numbers as VSIDs. */
static inline void mmu_table(void)
{
    for (volatile uint64_t *p = (volatile uint64_t *)HTAB; p < (volatile uint64_t *)(HTAB + 0x40000); p++)
        *p = 0;
    mmu_map(0, 0, 0, 24, PTE_RW);
    mmu_map(15, 0xF0000000ul, 0xF0000000ul, 12, PTE_IG | PTE_RW);
    mmu_map(15, 0xF0001000ul, 0xF0001000ul, 12, PTE_IG | PTE_RW);
    mmu_map(16, 0x100000000ul, 0x100000000ul, 24, PTE_RW);
}

/* This processor's SDR1 and SLB entries 0, 1 and 2 for them. */
static inline void mmu_identity(void)
{
    __asm__ volatile("ptesync; mtsdr1 %0; isync; slbia; isync" :: "r"(HTAB) : "memory");
    slbmte(0, 0, 0, SLB_L);
    slbmte(1, 0xF0000000ul, 15, 0);
    slbmte(2, 0x100000000ul, 16, SLB_L);
}

#endif
